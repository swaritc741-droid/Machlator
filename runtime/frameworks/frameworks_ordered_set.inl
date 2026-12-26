// NSOrderedSet and NSMutableOrderedSet: each object once, in the order they came (included by frameworks_foundation_more.inl,
// inside its namespace, after the sets). dmhost's Vulkan games collect the textures and buffers of an argument buffer in them.

struct OrderedSetObj : objc::ObjcObject {
    SetObj* members = new_set(g_cls_nsset);  // which objects are in, retained by it
    std::vector<void*> items;                // the same ones in order

    ~OrderedSetObj() { release_any(members); }
    size_t index_of(const void* o) const {
        const void* m = set_member(members, o);
        return m ? static_cast<size_t>(std::find(items.begin(), items.end(), m) - items.begin()) : items.size();
    }
    void insert(void* o, size_t at) {
        if (!o || at > items.size() || set_member(members, o)) return;
        set_add(members, o);
        items.insert(items.begin() + static_cast<ptrdiff_t>(at), o);
    }
    void remove_at(size_t i) {
        if (i >= items.size()) return;
        void* o = items[i];
        items.erase(items.begin() + static_cast<ptrdiff_t>(i));
        set_remove(members, o);
    }
};

void register_ordered_set() {
    using objc::IMP;
    using objc::ObjcClass;
    using objc::SEL;
    using O = OrderedSetObj;
    static ObjcClass* s_plain = nullptr;
    static ObjcClass* s_mutable = nullptr;
    s_plain = objc::register_class("NSOrderedSet", objc::lookup_class("NSObject"));
    s_mutable = objc::register_class("NSMutableOrderedSet", s_plain);
#define M(cls, sel, ...) objc::register_method(cls, sel, reinterpret_cast<IMP>(__VA_ARGS__))
#define CM(cls, sel, ...) objc::register_class_method(cls, sel, reinterpret_cast<IMP>(__VA_ARGS__))
    static const auto with = [](ObjcClass* c, const std::vector<void*>& objects) -> void* {
        auto* s = objc::make_object<O>(c);
        for (void* o : objects) s->insert(o, s->items.size());
        return s;  // +1
    };
    static const auto pooled = [](void* s) -> void* { return objc::autorelease_made(static_cast<objc::ObjcObject*>(s)); };
    static const auto of = [](void* c) { return fw_responds(c, "array") ? objects_of(fw_msg(c, "array")) : objects_of(c); };

    CM(s_plain, "alloc", +[](ObjcClass* c, SEL) -> void* { return objc::make_object<O>(c); });
    CM(s_plain, "orderedSet", +[](ObjcClass* c, SEL) -> void* { return pooled(with(c, {})); });
    CM(s_plain, "orderedSetWithObject:", +[](ObjcClass* c, SEL, void* o) -> void* { return pooled(with(c, {o})); });
    CM(s_plain, "orderedSetWithObjects:count:", +[](ObjcClass* c, SEL, void* const* o, uint64_t n) -> void* {
        return pooled(with(c, o ? std::vector<void*>(o, o + n) : std::vector<void*>{}));
    });
    for (const char* sel : {"orderedSetWithArray:", "orderedSetWithSet:", "orderedSetWithOrderedSet:"}) {
        CM(s_plain, sel, +[](ObjcClass* c, SEL, void* from) -> void* { return pooled(with(c, of(from))); });
    }
    CM(s_mutable, "orderedSetWithCapacity:", +[](ObjcClass* c, SEL, uint64_t) -> void* { return pooled(with(c, {})); });
    M(s_plain, "init", +[](O* s, SEL) -> void* { return s; });
    M(s_mutable, "initWithCapacity:", +[](O* s, SEL, uint64_t) -> void* { return s; });
    for (const char* sel : {"initWithArray:", "initWithSet:", "initWithOrderedSet:"}) {
        M(s_plain, sel, +[](O* s, SEL, void* from) -> void* {
            if (s) for (void* o : of(from)) s->insert(o, s->items.size());
            return s;
        });
    }

    M(s_plain, "count", +[](O* s, SEL) -> uint64_t { return s ? s->items.size() : 0; });
    for (const char* sel : {"objectAtIndex:", "objectAtIndexedSubscript:"}) {
        M(s_plain, sel, +[](O* s, SEL, uint64_t i) -> void* { return s && i < s->items.size() ? s->items[i] : nullptr; });
    }
    M(s_plain, "firstObject", +[](O* s, SEL) -> void* { return s && !s->items.empty() ? s->items.front() : nullptr; });
    M(s_plain, "lastObject", +[](O* s, SEL) -> void* { return s && !s->items.empty() ? s->items.back() : nullptr; });
    M(s_plain, "containsObject:", +[](O* s, SEL, void* o) -> bool { return s && set_member(s->members, o); });
    M(s_plain, "indexOfObject:", +[](O* s, SEL, void* o) -> uint64_t {
        const size_t i = s ? s->index_of(o) : 0;
        return s && i < s->items.size() ? i : kNsNotFound;
    });
    M(s_plain, "array", +[](O* s, SEL) -> void* {
        CFArrayObj* r = new_owning_array();
        for (void* o : s->items) arr_insert(r, r->items.size(), o);
        return pooled(r);
    });
    M(s_plain, "set", +[](O* s, SEL) -> void* { return set_with(g_cls_nsset, s->items); });
    M(s_plain, "objectEnumerator", +[](O* s, SEL) -> void* { return fw_msg(fw_msg(s, "array"), "objectEnumerator"); });
    M(s_plain, "countByEnumeratingWithState:objects:count:", +[](O* s, SEL, FastEnumState* st, void** room, size_t n) -> size_t {
        if (!s || !st || !room || st->state >= s->items.size()) return 0;
        n = std::min<size_t>(n, s->items.size() - st->state);
        std::copy_n(s->items.begin() + static_cast<ptrdiff_t>(st->state), n, room);
        st->state += n;
        st->items = room;
        st->mutations = &g_no_mutations;
        return n;
    });
    M(s_plain, "enumerateObjectsUsingBlock:", +[](O* s, SEL, void* blk) { fw_msg<void>(fw_msg(s, "array"), "enumerateObjectsUsingBlock:", blk); });
    for (const char* sel : {"isEqualToOrderedSet:", "isEqual:"}) {
        M(s_plain, sel, +[](O* s, SEL, void* other) -> bool {
            return other && class_is_kind(objc::object_class(other), s_plain) && fw_msg<bool>(fw_msg(s, "array"), "isEqualToArray:", fw_msg(other, "array"));
        });
    }
    M(s_plain, "hash", +[](O* s, SEL) -> uint64_t { return s ? s->items.size() : 0; });
    for (const char* sel : {"copy", "copyWithZone:"}) M(s_plain, sel, +[](O* s, SEL) -> void* { return with(s_plain, s->items); });
    for (const char* sel : {"mutableCopy", "mutableCopyWithZone:"}) M(s_plain, sel, +[](O* s, SEL) -> void* { return with(s_mutable, s->items); });

    M(s_mutable, "addObject:", +[](O* s, SEL, void* o) { s->insert(o, s->items.size()); });
    M(s_mutable, "addObjectsFromArray:", +[](O* s, SEL, void* a) {
        for (void* o : of(a)) s->insert(o, s->items.size());
    });
    M(s_mutable, "unionOrderedSet:", +[](O* s, SEL, void* a) {
        for (void* o : of(a)) s->insert(o, s->items.size());
    });
    M(s_mutable, "insertObject:atIndex:", +[](O* s, SEL, void* o, uint64_t i) { s->insert(o, i); });
    M(s_mutable, "removeObject:", +[](O* s, SEL, void* o) { s->remove_at(s->index_of(o)); });
    M(s_mutable, "removeObjectAtIndex:", +[](O* s, SEL, uint64_t i) { s->remove_at(i); });
    M(s_mutable, "removeAllObjects", +[](O* s, SEL) {
        s->items.clear();
        set_clear(s->members);
    });
#undef CM
#undef M
}
