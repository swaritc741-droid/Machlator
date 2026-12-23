// NSHashTable, NSMapTable, NSIndexSet and NSValue (included by frameworks_foundation_more.inl, inside its namespace).
//
// The two tables are the collections that may hold what they hold weakly, or as bare pointers that are no objects at all.
// Until 0.5.60 neither existed: a program that notes its GPU resources in one (nxnative, 2026-12-22) got nil, so nothing it
// put there was ever found again.

// How a table holds its members (NSPointerFunctionsOptions): the memory in the low byte, the way they compare above it.
struct PointerRules {
    enum Hold : uint8_t { kStrong, kWeak, kBare } hold = kStrong;
    bool by_value = true;  // strings, numbers and data by what they say; the rest is the same only as itself
    static PointerRules of(uint64_t options) {
        const uint64_t memory = options & 0xFF;
        PointerRules r;
        r.hold = memory == 0 ? kStrong : memory == 1 || memory == 5 ? kWeak : kBare;
        r.by_value = r.hold != kBare && (options & 0xFF00) == 0;
        return r;
    }
};

// One member of a table.
class HeldPointer {
public:
    HeldPointer(PointerRules::Hold hold, void* v) {
        if (hold == PointerRules::kWeak) {
            slot_ = new void*(nullptr);  // one address for as long as the runtime knows of it
            objc::weak_store(slot_, v);
        } else {
            v_ = v;
            strong_ = hold == PointerRules::kStrong;
            if (strong_) retain_any(v);
        }
    }
    HeldPointer(HeldPointer&& o) noexcept : v_(o.v_), slot_(o.slot_), strong_(o.strong_) {
        o.slot_ = nullptr;
        o.strong_ = false;
    }
    HeldPointer(const HeldPointer&) = delete;
    HeldPointer& operator=(HeldPointer&&) = delete;
    ~HeldPointer() {
        if (slot_) {
            objc::weak_store(slot_, nullptr);
            delete slot_;
        } else if (strong_) {
            release_any(v_);
        }
    }
    bool gone() const { return slot_ && !__atomic_load_n(slot_, __ATOMIC_ACQUIRE); }
    // A weakly held object is given with a reference of the autorelease pool's: it may go at any time.
    void* get() const {
        if (!slot_) return v_;
        auto* const v = static_cast<objc::ObjcObject*>(objc::weak_load_retained(slot_));
        if (!v) return nullptr;
        // Not autorelease_object with the reference just taken: a class outside the pools' care would keep it for good.
        objc::retain_autorelease(v, __builtin_return_address(0));
        objc::release_object(v);
        return v;
    }

private:
    void* v_ = nullptr;
    void** slot_ = nullptr;
    bool strong_ = false;
};

struct TableEntry {
    HeldPointer key;
    HeldPointer value;  // a hash table has none
    bool gone() const { return key.gone() || value.gone(); }
};
// As on a Mac no table guards itself: a program that shares one between threads has a lock around it.
struct PointerTable : objc::ObjcObject {
    PointerRules keys, values;
    std::unordered_map<std::string, TableEntry> entries;
    std::vector<void*> walk;  // what a for-in loop walks
    size_t sweep_at = 64;
};
objc::ObjcClass* g_cls_hash_table = nullptr;
objc::ObjcClass* g_cls_map_table = nullptr;

PointerTable* new_table(objc::ObjcClass* cls, uint64_t keys, uint64_t values) {
    auto* t = objc::make_object<PointerTable>(cls);
    t->keys = PointerRules::of(keys);
    t->values = PointerRules::of(values);
    return t;
}
std::string table_key(const PointerTable* t, const void* p) {
    // A bare pointer is never looked into.
    if (t->keys.by_value && (cf_is_string(p) || cf_kind_of(p) == CfKind::kNumber || cf_kind_of(p) == CfKind::kData)) return set_key(p);
    return "\x01" + std::string(reinterpret_cast<const char*>(&p), sizeof(p));  // short: no heap
}
using TableAt = std::unordered_map<std::string, TableEntry>::iterator;
TableAt table_find(PointerTable* t, const void* key) {
    const TableAt end = t->entries.end();
    if (!key && t->keys.hold != PointerRules::kBare) return end;
    if (const TableAt it = t->entries.find(table_key(t, key)); it != end) return it->second.gone() ? end : it;
    if (t->keys.by_value && game_equality(key)) {
        for (TableAt it = t->entries.begin(); it != end; ++it) {
            void* const other = it->second.gone() ? nullptr : it->second.key.get();
            if (other && fw_msg<bool>(key, "isEqual:", other)) return it;
        }
    }
    return end;
}
// Taken out first, let go after: a member's -dealloc may come back to this table.
void table_remove(PointerTable* t, const void* key) {
    if (!t) return;
    if (const TableAt it = table_find(t, key); it != t->entries.end()) {
        const auto node = t->entries.extract(it);
    }
}
void table_clear(PointerTable* t) {
    if (!t) return;
    std::unordered_map<std::string, TableEntry> old;
    old.swap(t->entries);
}
void table_put(PointerTable* t, void* key, void* value) {
    if (!t || (!key && t->keys.hold != PointerRules::kBare)) return;
    if (t->entries.size() >= t->sweep_at) {  // what has died since the last time
        std::vector<std::unordered_map<std::string, TableEntry>::node_type> dead;
        for (TableAt it = t->entries.begin(); it != t->entries.end();) {
            const TableAt at = it++;
            if (at->second.gone()) dead.push_back(t->entries.extract(at));
        }
        t->sweep_at = std::max<size_t>(64, t->entries.size() * 2);
    }
    TableEntry made{HeldPointer(t->keys.hold, key), HeldPointer(t->values.hold, value)};  // held before the old one goes
    table_remove(t, key);
    std::string k = table_key(t, key);
    const auto dead = t->entries.extract(k);  // the same address, another object: the one before is gone
    t->entries.emplace(std::move(k), std::move(made));
}
uint64_t table_count(const PointerTable* t) {
    uint64_t n = 0;
    if (t) for (const auto& kv : t->entries) n += !kv.second.gone();
    return n;
}
std::vector<void*> table_members(PointerTable* t, bool values) {
    std::vector<void*> out;
    if (!t) return out;
    out.reserve(t->entries.size());
    const bool bare = (values ? t->values : t->keys).hold == PointerRules::kBare;
    for (const auto& kv : t->entries) {
        if (kv.second.gone()) continue;
        void* const v = (values ? kv.second.value : kv.second.key).get();
        if (v || bare) out.push_back(v);
    }
    return out;
}
CFArrayObj* table_array(PointerTable* t, bool values) {  // +1
    const bool bare = t && (values ? t->values : t->keys).hold == PointerRules::kBare;
    CFArrayObj* a = bare ? static_cast<CFArrayObj*>(new_array()) : new_owning_array();
    for (void* v : table_members(t, values)) {
        if (bare) a->items.push_back(v);
        else arr_insert(a, a->items.size(), v);
    }
    return a;
}
size_t table_walk(PointerTable* t, objc::SEL, FastEnumState* st, void**, size_t) {
    if (!t || !st || st->state != 0) return 0;
    t->walk = table_members(t, false);
    st->state = 1;
    st->items = t->walk.data();
    st->mutations = &g_no_mutations;
    return t->walk.size();
}

struct IndexSetObj : objc::ObjcObject {
    IndexRuns runs;
};
objc::ObjcClass* g_cls_index_set = nullptr;
objc::ObjcClass* g_cls_mutable_index_set = nullptr;
IndexSetObj* new_index_set(objc::ObjcClass* cls) { return objc::make_object<IndexSetObj>(cls); }
const IndexRuns& runs_of(const IndexSetObj* s) {
    static const IndexRuns none;
    return s ? s->runs : none;
}

// NSValue: the bytes of a C value and its type as the compiler writes it.
struct ValueObj : objc::ObjcObject {
    std::string bytes, type;
};
objc::ObjcClass* g_cls_nsvalue = nullptr;
// The size and alignment of one encoded type; `p` goes past it. 0 for what has none (void, a function, a bit field).
size_t encoded_size(const char*& p, size_t& align) {
    while (*p && std::strchr("rnNoORV", *p)) ++p;  // const, in, out ...
    const auto plain = [&](size_t n) { ++p; return align = n; };
    switch (*p) {
        case 'c': case 'C': case 'B': return plain(1);
        case 's': case 'S': return plain(2);
        case 'i': case 'I': case 'l': case 'L': case 'f': return plain(4);
        case 'q': case 'Q': case 'd': case ':': case '#': case '*': return plain(8);
        case 'D': return plain(16);
        case '@':
            ++p;
            if (*p == '?') ++p;
            if (*p == '"') for (++p; *p && *p++ != '"';) {}
            return align = 8;
        case '^': {
            ++p;
            size_t a = 1;
            encoded_size(p, a);
            return align = 8;
        }
        case '[': {
            uint64_t n = 0;
            for (++p; *p >= '0' && *p <= '9'; ++p) n = n * 10 + static_cast<uint64_t>(*p - '0');
            const size_t one = encoded_size(p, align);
            if (*p == ']') ++p;
            return one * n;
        }
        case '{': case '(': {
            const bool all = *p == '{';
            const char close = all ? '}' : ')';
            size_t size = 0, most = 1;
            while (*p && *p != '=' && *p != close) ++p;
            if (*p == '=') ++p;
            while (*p && *p != close) {
                if (*p == '"') {  // a field's name
                    for (++p; *p && *p++ != '"';) {}
                    continue;
                }
                size_t a = 1;
                const char* const before = p;
                const size_t n = encoded_size(p, a);
                if (p == before) break;
                most = std::max(most, a);
                size = all ? (size + a - 1) / a * a + n : std::max(size, n);
            }
            if (*p == close) ++p;
            align = most;
            return (size + most - 1) / most * most;
        }
        default:
            if (*p) ++p;
            align = 1;
            return 0;
    }
}
void* new_value(const void* bytes, size_t n, const char* type) {
    auto* v = objc::make_object<ValueObj>(g_cls_nsvalue);
    v->bytes.assign(static_cast<const char*>(bytes), n);
    v->type = type;
    return v;
}
void* value_of_type(const void* bytes, const char* type) {
    const char* p = type ? type : "";
    size_t align = 1;
    const size_t n = encoded_size(p, align);
    return bytes && n ? new_value(bytes, n, type) : nullptr;
}
template <typename T>
T value_as(const ValueObj* v) {
    T out{};
    if (v) std::memcpy(&out, v->bytes.data(), std::min(sizeof(T), v->bytes.size()));
    return out;
}
struct ValuePair { double a, b; };        // NSPoint, NSSize
struct ValueRect { double x, y, w, h; };

void register_pointer_tables() {
    using objc::IMP;
    using objc::ObjcClass;
    using objc::ObjcObject;
    using objc::SEL;
    ObjcClass* const nsobj = objc::lookup_class("NSObject");
    const auto cls_for = [&](const char* name, ObjcClass* super) {
        ObjcClass* c = objc::lookup_class(name);
        return c ? c : objc::register_class(name, super);
    };
#define M(cls, sel, ...) objc::register_method(cls, sel, reinterpret_cast<IMP>(__VA_ARGS__))
#define CM(cls, sel, ...) objc::register_class_method(cls, sel, reinterpret_cast<IMP>(__VA_ARGS__))
#define AM(cls, sel, ...) add_method(cls, sel, reinterpret_cast<IMP>(__VA_ARGS__))
    constexpr uint64_t kStrong = 0, kWeak = 5;

    // --- NSHashTable ----------------------------------------------------------------------------------------------
    ObjcClass* const h = g_cls_hash_table = cls_for("NSHashTable", nsobj);
    CM(h, "alloc", +[](ObjcClass* c, SEL) -> void* { return new_table(c, kStrong, 2); });
    CM(h, "allocWithZone:", +[](ObjcClass* c, SEL, void*) -> void* { return new_table(c, kStrong, 2); });
    CM(h, "hashTableWithOptions:", +[](ObjcClass* c, SEL, uint64_t o) -> void* { return objc::autorelease_object(new_table(c, o, 2)); });
    for (const char* sel : {"weakObjectsHashTable", "hashTableWithWeakObjects"}) {
        CM(h, sel, +[](ObjcClass* c, SEL) -> void* { return objc::autorelease_object(new_table(c, kWeak, 2)); });
    }
    M(h, "init", +[](PointerTable* t, SEL) -> void* { return t; });
    M(h, "initWithOptions:capacity:", +[](PointerTable* t, SEL, uint64_t o, uint64_t) -> void* {
        if (t) t->keys = PointerRules::of(o);
        return t;
    });
    M(h, "count", +[](PointerTable* t, SEL) -> uint64_t { return table_count(t); });
    M(h, "member:", +[](PointerTable* t, SEL, void* o) -> void* {
        if (!t) return nullptr;
        const TableAt it = table_find(t, o);
        return it == t->entries.end() ? nullptr : it->second.key.get();
    });
    M(h, "containsObject:", +[](PointerTable* t, SEL, void* o) -> bool { return t && table_find(t, o) != t->entries.end(); });
    M(h, "addObject:", +[](PointerTable* t, SEL, void* o) {
        if (t && table_find(t, o) == t->entries.end()) table_put(t, o, nullptr);
    });
    M(h, "removeObject:", +[](PointerTable* t, SEL, void* o) { table_remove(t, o); });
    M(h, "removeAllObjects", +[](PointerTable* t, SEL) { table_clear(t); });
    M(h, "anyObject", +[](PointerTable* t, SEL) -> void* {
        const std::vector<void*> all = table_members(t, false);
        return all.empty() ? nullptr : all.front();
    });
    M(h, "allObjects", +[](PointerTable* t, SEL) -> void* { return objc::autorelease_made(table_array(t, false)); });
    M(h, "objectEnumerator", +[](PointerTable* t, SEL) -> void* { return new_enumerator(table_array(t, false)); });
    M(h, "setRepresentation", +[](PointerTable* t, SEL) -> void* { return set_with(g_cls_nsset, table_members(t, false)); });
    M(h, "countByEnumeratingWithState:objects:count:", &table_walk);
    M(h, "unionHashTable:", +[](PointerTable* t, SEL, PointerTable* o) {
        for (void* v : table_members(o, false)) {
            if (t && table_find(t, v) == t->entries.end()) table_put(t, v, nullptr);
        }
    });
    M(h, "minusHashTable:", +[](PointerTable* t, SEL, PointerTable* o) {
        for (void* v : table_members(o, false)) table_remove(t, v);
    });
    M(h, "intersectHashTable:", +[](PointerTable* t, SEL, PointerTable* o) {
        for (void* v : table_members(t, false)) {
            if (!o || table_find(o, v) == o->entries.end()) table_remove(t, v);
        }
    });

    // --- NSMapTable -----------------------------------------------------------------------------------------------
    ObjcClass* const m = g_cls_map_table = cls_for("NSMapTable", nsobj);
    CM(m, "alloc", +[](ObjcClass* c, SEL) -> void* { return new_table(c, kStrong, kStrong); });
    CM(m, "allocWithZone:", +[](ObjcClass* c, SEL, void*) -> void* { return new_table(c, kStrong, kStrong); });
    CM(m, "mapTableWithKeyOptions:valueOptions:", +[](ObjcClass* c, SEL, uint64_t k, uint64_t v) -> void* {
        return objc::autorelease_object(new_table(c, k, v));
    });
    for (const char* sel : {"strongToStrongObjectsMapTable", "mapTableWithStrongToStrongObjects"}) {
        CM(m, sel, +[](ObjcClass* c, SEL) -> void* { return objc::autorelease_object(new_table(c, kStrong, kStrong)); });
    }
    for (const char* sel : {"weakToStrongObjectsMapTable", "mapTableWithWeakToStrongObjects"}) {
        CM(m, sel, +[](ObjcClass* c, SEL) -> void* { return objc::autorelease_object(new_table(c, kWeak, kStrong)); });
    }
    for (const char* sel : {"strongToWeakObjectsMapTable", "mapTableWithStrongToWeakObjects"}) {
        CM(m, sel, +[](ObjcClass* c, SEL) -> void* { return objc::autorelease_object(new_table(c, kStrong, kWeak)); });
    }
    for (const char* sel : {"weakToWeakObjectsMapTable", "mapTableWithWeakToWeakObjects"}) {
        CM(m, sel, +[](ObjcClass* c, SEL) -> void* { return objc::autorelease_object(new_table(c, kWeak, kWeak)); });
    }
    M(m, "init", +[](PointerTable* t, SEL) -> void* { return t; });
    M(m, "initWithKeyOptions:valueOptions:capacity:", +[](PointerTable* t, SEL, uint64_t k, uint64_t v, uint64_t) -> void* {
        if (t) {
            t->keys = PointerRules::of(k);
            t->values = PointerRules::of(v);
        }
        return t;
    });
    M(m, "count", +[](PointerTable* t, SEL) -> uint64_t { return table_count(t); });
    M(m, "objectForKey:", +[](PointerTable* t, SEL, void* k) -> void* {
        if (!t) return nullptr;
        const TableAt it = table_find(t, k);
        return it == t->entries.end() ? nullptr : it->second.value.get();
    });
    M(m, "setObject:forKey:", +[](PointerTable* t, SEL, void* v, void* k) {
        if (!t) return;
        if (!v && t->values.hold != PointerRules::kBare) table_remove(t, k);
        else table_put(t, k, v);
    });
    M(m, "removeObjectForKey:", +[](PointerTable* t, SEL, void* k) { table_remove(t, k); });
    M(m, "removeAllObjects", +[](PointerTable* t, SEL) { table_clear(t); });
    M(m, "keyEnumerator", +[](PointerTable* t, SEL) -> void* { return new_enumerator(table_array(t, false)); });
    M(m, "objectEnumerator", +[](PointerTable* t, SEL) -> void* { return new_enumerator(table_array(t, true)); });
    M(m, "countByEnumeratingWithState:objects:count:", &table_walk);
    for (ObjcClass* c : {h, m}) {
        for (const char* sel : {"copy", "copyWithZone:"}) {
            M(c, sel, +[](PointerTable* t, SEL) -> void* {
                if (!t) return nullptr;
                PointerTable* n = new_table(const_cast<ObjcClass*>(objc::object_class(t)), 0, 0);
                n->keys = t->keys;
                n->values = t->values;
                for (const auto& kv : t->entries) {
                    if (!kv.second.gone()) table_put(n, kv.second.key.get(), kv.second.value.get());
                }
                return n;
            });
        }
    }

    // --- NSIndexSet / NSMutableIndexSet ---------------------------------------------------------------------------
    ObjcClass* const ix = g_cls_index_set = cls_for("NSIndexSet", nsobj);
    ObjcClass* const mix = g_cls_mutable_index_set = cls_for("NSMutableIndexSet", ix);
    for (ObjcClass* c : {ix, mix}) {
        CM(c, "alloc", +[](ObjcClass* k, SEL) -> void* { return new_index_set(k); });
        CM(c, "allocWithZone:", +[](ObjcClass* k, SEL, void*) -> void* { return new_index_set(k); });
    }
    CM(ix, "indexSet", +[](ObjcClass* c, SEL) -> void* { return objc::autorelease_object(new_index_set(c)); });
    CM(ix, "indexSetWithIndex:", +[](ObjcClass* c, SEL, uint64_t i) -> void* {
        IndexSetObj* s = new_index_set(c);
        s->runs.add(i, 1);
        return objc::autorelease_object(s);
    });
    CM(ix, "indexSetWithIndexesInRange:", +[](ObjcClass* c, SEL, NsRange r) -> void* {
        IndexSetObj* s = new_index_set(c);
        s->runs.add(r.location, r.length);
        return objc::autorelease_object(s);
    });
    M(ix, "init", +[](IndexSetObj* s, SEL) -> void* { return s; });
    M(ix, "initWithIndex:", +[](IndexSetObj* s, SEL, uint64_t i) -> void* { if (s) s->runs.add(i, 1); return s; });
    M(ix, "initWithIndexesInRange:", +[](IndexSetObj* s, SEL, NsRange r) -> void* { if (s) s->runs.add(r.location, r.length); return s; });
    M(ix, "initWithIndexSet:", +[](IndexSetObj* s, SEL, const IndexSetObj* o) -> void* { if (s) s->runs = runs_of(o); return s; });
    M(ix, "count", +[](const IndexSetObj* s, SEL) -> uint64_t { return runs_of(s).count(); });
    M(ix, "firstIndex", +[](const IndexSetObj* s, SEL) -> uint64_t { return runs_of(s).first(); });
    M(ix, "lastIndex", +[](const IndexSetObj* s, SEL) -> uint64_t { return runs_of(s).last(); });
    M(ix, "containsIndex:", +[](const IndexSetObj* s, SEL, uint64_t i) -> bool { return runs_of(s).has(i); });
    M(ix, "containsIndexesInRange:", +[](const IndexSetObj* s, SEL, NsRange r) -> bool {
        return r.length != 0 && runs_of(s).count_in(r.location, r.length) == r.length;
    });
    M(ix, "intersectsIndexesInRange:", +[](const IndexSetObj* s, SEL, NsRange r) -> bool { return runs_of(s).count_in(r.location, r.length) != 0; });
    M(ix, "countOfIndexesInRange:", +[](const IndexSetObj* s, SEL, NsRange r) -> uint64_t { return runs_of(s).count_in(r.location, r.length); });
    M(ix, "containsIndexes:", +[](const IndexSetObj* s, SEL, const IndexSetObj* o) -> bool {
        for (const auto& [a, b] : runs_of(o).runs()) {
            if (runs_of(s).count_in(a, b - a) != b - a) return false;
        }
        return true;
    });
    M(ix, "indexGreaterThanIndex:", +[](const IndexSetObj* s, SEL, uint64_t i) -> uint64_t { return runs_of(s).at_or_after(i + 1); });
    M(ix, "indexGreaterThanOrEqualToIndex:", +[](const IndexSetObj* s, SEL, uint64_t i) -> uint64_t { return runs_of(s).at_or_after(i); });
    M(ix, "indexLessThanIndex:", +[](const IndexSetObj* s, SEL, uint64_t i) -> uint64_t { return i == 0 ? kNsNotFound : runs_of(s).at_or_before(i - 1); });
    M(ix, "indexLessThanOrEqualToIndex:", +[](const IndexSetObj* s, SEL, uint64_t i) -> uint64_t { return runs_of(s).at_or_before(i); });
    M(ix, "getIndexes:maxCount:inIndexRange:", +[](const IndexSetObj* s, SEL, uint64_t* out, uint64_t max, NsRange* r) -> uint64_t {
        uint64_t n = 0, at = r ? r->location : 0;
        const uint64_t end = r ? (r->length > UINT64_MAX - at ? UINT64_MAX : at + r->length) : UINT64_MAX;
        while (out && n < max) {
            const uint64_t i = runs_of(s).at_or_after(at);
            if (i == kNsNotFound || i >= end) break;
            out[n++] = i;
            at = i + 1;
        }
        if (r) *r = {at, end - std::min(at, end)};
        return n;
    });
    M(ix, "enumerateIndexesUsingBlock:", +[](const IndexSetObj* s, SEL, void* blk) {
        const IndexRuns runs = runs_of(s);
        bool stop = false;
        for (const auto& [a, b] : runs.runs()) {
            for (uint64_t i = a; blk && i < b && !stop; ++i) invoke_block(blk, i, &stop);
        }
    });
    M(ix, "enumerateRangesUsingBlock:", +[](const IndexSetObj* s, SEL, void* blk) {
        const IndexRuns runs = runs_of(s);
        bool stop = false;
        for (const auto& [a, b] : runs.runs()) {
            if (blk && !stop) invoke_block(blk, NsRange{a, b - a}, &stop);
        }
    });
    for (const char* sel : {"isEqualToIndexSet:", "isEqual:"}) {
        M(ix, sel, +[](const IndexSetObj* s, SEL, IndexSetObj* o) -> bool {
            return s == o || (o && class_is_kind(objc::object_class(o), g_cls_index_set) && runs_of(s) == o->runs);
        });
    }
    M(ix, "hash", +[](const IndexSetObj* s, SEL) -> uint64_t { return runs_of(s).count(); });
    const auto copy_as = [&](std::initializer_list<const char*> sels, void* (*fn)(const IndexSetObj*, SEL)) {
        for (const char* sel : sels) M(ix, sel, fn);
    };
    copy_as({"copy", "copyWithZone:"}, +[](const IndexSetObj* s, SEL) -> void* {
        IndexSetObj* c = new_index_set(g_cls_index_set);
        c->runs = runs_of(s);
        return c;
    });
    copy_as({"mutableCopy", "mutableCopyWithZone:"}, +[](const IndexSetObj* s, SEL) -> void* {
        IndexSetObj* c = new_index_set(g_cls_mutable_index_set);
        c->runs = runs_of(s);
        return c;
    });
    M(mix, "addIndex:", +[](IndexSetObj* s, SEL, uint64_t i) { if (s) s->runs.add(i, 1); });
    M(mix, "addIndexes:", +[](IndexSetObj* s, SEL, const IndexSetObj* o) { if (s) s->runs.add(runs_of(o)); });
    M(mix, "addIndexesInRange:", +[](IndexSetObj* s, SEL, NsRange r) { if (s) s->runs.add(r.location, r.length); });
    M(mix, "removeIndex:", +[](IndexSetObj* s, SEL, uint64_t i) { if (s) s->runs.remove(i, 1); });
    M(mix, "removeIndexes:", +[](IndexSetObj* s, SEL, const IndexSetObj* o) { if (s) s->runs.remove(runs_of(o)); });
    M(mix, "removeIndexesInRange:", +[](IndexSetObj* s, SEL, NsRange r) { if (s) s->runs.remove(r.location, r.length); });
    M(mix, "removeAllIndexes", +[](IndexSetObj* s, SEL) { if (s) s->runs.clear(); });
    // What an array does with one.
    AM(g_cls_nsarray, "objectsAtIndexes:", +[](CFArrayObj* a, SEL, const IndexSetObj* s) -> void* {
        CFArrayObj* r = new_owning_array();
        for (const auto& [from, to] : runs_of(s).runs()) {
            for (uint64_t i = from; a && i < to && i < a->items.size(); ++i) arr_insert(r, r->items.size(), a->items[i]);
        }
        return objc::autorelease_object(r);
    });
    AM(g_cls_nsarray, "indexesOfObjectsPassingTest:", +[](CFArrayObj* a, SEL, void* blk) -> void* {
        IndexSetObj* s = new_index_set(g_cls_index_set);
        const std::vector<void*> items = a && blk ? a->items : std::vector<void*>();
        bool stop = false;
        for (size_t i = 0; i < items.size() && !stop; ++i) {
            if (call_block<bool>(blk, items[i], static_cast<uint64_t>(i), &stop)) s->runs.add(i, 1);
        }
        return objc::autorelease_object(s);
    });
    AM(objc::lookup_class("NSMutableArray"), "removeObjectsAtIndexes:", +[](CFArrayObj* a, SEL, const IndexSetObj* s) {
        if (!a) return;
        const IndexRuns runs = runs_of(s);
        for (auto it = runs.runs().rbegin(); it != runs.runs().rend(); ++it) {
            if (it->first < a->items.size()) arr_erase(a, it->first, it->second);
        }
    });

    // --- NSValue --------------------------------------------------------------------------------------------------
    ObjcClass* const v = g_cls_nsvalue = cls_for("NSValue", nsobj);
    CM(v, "valueWithPointer:", +[](ObjcClass*, SEL, const void* p) -> void* {
        return objc::autorelease_object(static_cast<ObjcObject*>(new_value(&p, sizeof(p), "^v")));
    });
    CM(v, "valueWithNonretainedObject:", +[](ObjcClass*, SEL, const void* p) -> void* {
        return objc::autorelease_object(static_cast<ObjcObject*>(new_value(&p, sizeof(p), "@")));
    });
    CM(v, "valueWithRange:", +[](ObjcClass*, SEL, NsRange r) -> void* {
        return objc::autorelease_object(static_cast<ObjcObject*>(new_value(&r, sizeof(r), "{_NSRange=QQ}")));
    });
    CM(v, "valueWithPoint:", +[](ObjcClass*, SEL, ValuePair p) -> void* {
        return objc::autorelease_object(static_cast<ObjcObject*>(new_value(&p, sizeof(p), "{CGPoint=dd}")));
    });
    CM(v, "valueWithSize:", +[](ObjcClass*, SEL, ValuePair p) -> void* {
        return objc::autorelease_object(static_cast<ObjcObject*>(new_value(&p, sizeof(p), "{CGSize=dd}")));
    });
    CM(v, "valueWithRect:", +[](ObjcClass*, SEL, ValueRect r) -> void* {
        return objc::autorelease_object(static_cast<ObjcObject*>(new_value(&r, sizeof(r), "{CGRect={CGPoint=dd}{CGSize=dd}}")));
    });
    for (const char* sel : {"valueWithBytes:objCType:", "value:withObjCType:"}) {
        CM(v, sel, +[](ObjcClass*, SEL, const void* bytes, const char* type) -> void* {
            return objc::autorelease_object(static_cast<ObjcObject*>(value_of_type(bytes, type)));
        });
    }
    CM(v, "alloc", +[](ObjcClass* c, SEL) -> void* { return objc::make_object<ValueObj>(c); });
    M(v, "initWithBytes:objCType:", +[](ValueObj* s, SEL, const void* bytes, const char* type) -> void* {
        const char* p = type ? type : "";
        size_t align = 1;
        const size_t n = encoded_size(p, align);
        if (s && bytes) {
            s->bytes.assign(static_cast<const char*>(bytes), n);
            s->type = type ? type : "";
        }
        return s;
    });
    for (const char* sel : {"pointerValue", "nonretainedObjectValue"}) {
        M(v, sel, +[](const ValueObj* s, SEL) -> void* { return value_as<void*>(s); });
    }
    M(v, "rangeValue", +[](const ValueObj* s, SEL) -> NsRange { return value_as<NsRange>(s); });
    M(v, "pointValue", +[](const ValueObj* s, SEL) -> ValuePair { return value_as<ValuePair>(s); });
    M(v, "sizeValue", +[](const ValueObj* s, SEL) -> ValuePair { return value_as<ValuePair>(s); });
#if defined(__aarch64__)  // a structure given back in registers there only
    M(v, "rectValue", +[](const ValueObj* s, SEL) -> ValueRect { return value_as<ValueRect>(s); });
#endif
    M(v, "objCType", +[](const ValueObj* s, SEL) -> const char* { return s ? s->type.c_str() : ""; });
    M(v, "getValue:", +[](const ValueObj* s, SEL, void* out) { if (s && out) std::memcpy(out, s->bytes.data(), s->bytes.size()); });
    M(v, "getValue:size:", +[](const ValueObj* s, SEL, void* out, uint64_t n) {
        if (s && out) std::memcpy(out, s->bytes.data(), std::min<size_t>(n, s->bytes.size()));
    });
    for (const char* sel : {"isEqual:", "isEqualToValue:"}) {
        M(v, sel, +[](const ValueObj* s, SEL, ValueObj* o) -> bool {
            return s == o || (s && o && objc::object_class(o) == g_cls_nsvalue && s->bytes == o->bytes && s->type == o->type);
        });
    }
    M(v, "hash", +[](const ValueObj* s, SEL) -> uint64_t { return s ? std::hash<std::string>()(s->bytes) : 0; });

    // --- What NSFileManager says of a file, by name -----------------------------------------------------------------
    AM(g_cls_nsdict, "fileSize", +[](CFDictObj* d, SEL) -> uint64_t {
        const auto it = d ? d->kv.find("NSFileSize") : DictStore::iterator();
        return d && it != d->kv.end() ? static_cast<uint64_t>(number_as_int(it->second)) : 0;
    });
    const auto file_attribute = [&](const char* sel, IMP imp) { add_method(g_cls_nsdict, sel, imp); };
    file_attribute("fileType", reinterpret_cast<IMP>(+[](CFDictObj* d, SEL) -> void* {
        const auto it = d ? d->kv.find("NSFileType") : DictStore::iterator();
        return d && it != d->kv.end() ? it->second : nullptr;
    }));
    file_attribute("fileModificationDate", reinterpret_cast<IMP>(+[](CFDictObj* d, SEL) -> void* {
        const auto it = d ? d->kv.find("NSFileModificationDate") : DictStore::iterator();
        return d && it != d->kv.end() ? it->second : nullptr;
    }));
#undef AM
#undef CM
#undef M
}
