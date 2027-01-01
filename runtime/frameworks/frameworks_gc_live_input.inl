// Part of frameworks_core.cpp (after frameworks_foundation_more.inl, in namespace machlator::frameworks): the pad as
// macOS 14 gives it to a program, -[GCController input] (GCControllerLiveInput, GCControllerInputState, the protocols
// GCDevicePhysicalInput / GCDevicePhysicalInputState / GCDevicePhysicalInputStateDiff and those of the elements).
//
// Found with Hades packed by the NX2Apple front end (log of 2026-12-23, 0.5.77): it takes the pad from +controllers, asks
// it for -input and reads nothing else, so with nil there no press ever came. Every game may ask for it.
//
// The live input answers with the values the game was shown last. A state (-capture, -nextInputState) is a frozen copy
// with its own elements; one is used again only when nobody holds it any more. The elements are the classes of the older
// interface: a button is its own -pressedInput and -touchedInput, a direction pad's parts are its inputs.
//
//   -elementValueDidChangeHandler   void (^)(id<GCDevicePhysicalInput>, id<GCPhysicalInputElement>)
//   -inputStateAvailableHandler     void (^)(id<GCDevicePhysicalInput>)
//   -valueDidChangeHandler          void (^)(id<GCPhysicalInputElement>, id<GCLinearInput or GCAxisInput>, float)
//   -pressedDidChangeHandler, -touchedDidChangeHandler  void (^)(id<GCPhysicalInputElement>, id<...>, BOOL)

namespace {

using GcLiveChangedFn = void (*)(void*, void*, void*);
using GcLiveStateFn = void (*)(void*, void*);
using GcLiveValueFn = void (*)(void*, void*, void*, float);
using GcLiveFlagFn = void (*)(void*, void*, void*, bool);
using GcLivePointFn = void (*)(void*, void*, void*, float, float);
struct GcPoint {
    float x, y;
};

constexpr int kGcLiveElements = kSlotPadBase + 3;  // the buttons in the order of their slots, then the three pads
constexpr size_t kGcLiveStates = 64;               // states held by the game at a time; more share
constexpr int64_t kGcLiveDepth = 64;

// GCPhysicalInputElementCollection: elements by name; a for-in loop walks the elements, not the names.
struct GCElementListObj : objc::ObjcObject {
    GCElementObj* items[kGcLiveElements];
    int count;
    void* by_name;
};
struct GCInputStateObj : objc::ObjcObject {
    GCGamepadObj* gp;              // the pad's own values, or a frozen copy
    GCElementListObj* lists[5];    // -elements, -buttons, -axes, -switches, -dpads
    uint32_t changed;              // since the state before it, by element
    bool compared;                 // from -nextInputState: `changed` is known
    // The live input only.
    void* queue;
    void* changed_handler;
    void* state_handler;
    std::atomic<int64_t> depth;
};
struct GcQueuedState {
    float values[kSlotCount];
    double when[kSlotCount];
    double stamp;
    uint32_t changed;
};

std::atomic<GCInputStateObj*> g_gc_live{nullptr};  // once the game has asked for it
std::mutex g_gc_live_mtx;                          // the states and the queue
std::vector<GCInputStateObj*> g_gc_states;
size_t g_gc_state_next = 0;
std::deque<GcQueuedState> g_gc_state_queue;
objc::ObjcClass* g_cls_gc_live = nullptr;
objc::ObjcClass* g_cls_gc_state = nullptr;
objc::ObjcClass* g_cls_gc_list = nullptr;

template <typename F>
void gc_method(objc::ObjcClass* cls, const char* sel, F fn) {
    objc::register_method(cls, sel, ::machlator::x86::host_fn(+fn));
}

GCElementObj* gc_live_element(const GCGamepadObj* gp, int i) {
    return i < kSlotPadBase ? gp->buttons[i] : gp->pads[i - kSlotPadBase];
}
GCElementListObj* gc_make_list(const GCGamepadObj* gp, int first, int last) {
    auto* l = static_cast<GCElementListObj*>(objc::alloc_object(g_cls_gc_list, sizeof(GCElementListObj)));
    const void* names[kGcLiveElements];
    const void* items[kGcLiveElements];
    for (int i = first; i < last; ++i) {
        GCElementObj* e = gc_live_element(gp, i);
        names[l->count] = framework_string_constant(e->input_name);
        items[l->count] = e;
        l->items[l->count++] = e;
    }
    l->by_name = cf_dict_create(nullptr, names, items, l->count, nullptr, nullptr);
    return l;
}
GCInputStateObj* gc_make_state(objc::ObjcClass* cls, GCGamepadObj* gp) {
    auto* s = static_cast<GCInputStateObj*>(objc::alloc_object(cls, sizeof(GCInputStateObj)));
    s->gp = gp;
    // A pad of this kind has no elements of its own that are axes or switches: a thumbstick is a direction pad.
    static constexpr int kRange[5][2] = {
        {0, kGcLiveElements}, {0, kSlotPadBase}, {0, 0}, {0, 0}, {kSlotPadBase, kGcLiveElements}};
    for (int i = 0; i < 5; ++i) s->lists[i] = gc_make_list(gp, kRange[i][0], kRange[i][1]);
    return s;
}

// A state nobody holds, held for the caller until its autorelease pool goes. g_gc_live_mtx held.
GCInputStateObj* gc_free_state(const void* ra) {
    GCInputStateObj* s = nullptr;
    for (size_t i = 0; i < g_gc_states.size() && !s; ++i) {
        GCInputStateObj* c = g_gc_states[(g_gc_state_next + i) % g_gc_states.size()];
        if (objc::retain_count(c) <= 1) {
            s = c;
            g_gc_state_next += i + 1;
        }
    }
    if (!s && g_gc_states.size() < kGcLiveStates) {
        GCControllerObj* c = g_gc_build_controller ? g_gc_build_controller(true) : nullptr;
        if (!c) return nullptr;
        c->gamepad->controller = g_vctrl;
        g_gc_states.push_back(s = gc_make_state(g_cls_gc_state, c->gamepad));
    }
    if (!s) s = g_gc_states[g_gc_state_next++ % g_gc_states.size()];
    objc::retain_autorelease(s, ra);
    return s;
}

double gc_state_stamp(const GCInputStateObj* s) {
    return !s ? 0.0 : s->gp->is_snap ? s->gp->stamp : g_gp_shown_s.load(std::memory_order_acquire);
}
double gc_elem_when(const GCElementObj* e) {
    if (!e) return 0.0;
    const int slot = e->kind == kGcPad ? kSlotPadBase + e->slot * 6 + 4 : e->slot;
    const auto* gp = static_cast<const GCGamepadObj*>(e->gamepad);
    if (!gp || slot < 0 || slot >= kSlotCount) return 0.0;
    const auto at = [&](int s) { return gp->is_snap ? gp->when[s] : g_gp_when_s[s].load(std::memory_order_relaxed); };
    return e->kind == kGcPad ? std::max(at(slot), at(slot + 1)) : at(slot);
}

void* gc_capture_state(GCInputStateObj* in, objc::SEL) {
    if (!in) return nullptr;
    std::lock_guard lock(g_gc_live_mtx);
    GCInputStateObj* s = gc_free_state(__builtin_return_address(0));
    if (!s) return nullptr;
    // The time first: values that change meanwhile look older than they are, and are read again with their own event.
    s->gp->stamp = g_gp_shown_s.load(std::memory_order_acquire);
    for (int i = 0; i < kSlotCount; ++i) {
        s->gp->snap[i] = gp_slot_value(i);
        s->gp->when[i] = g_gp_when_s[i].load(std::memory_order_relaxed);
    }
    s->changed = 0;
    s->compared = false;
    return s;
}
void* gc_next_state(GCInputStateObj* in, objc::SEL) {
    if (!in) return nullptr;
    std::lock_guard lock(g_gc_live_mtx);
    if (g_gc_state_queue.empty()) return nullptr;
    GCInputStateObj* s = gc_free_state(__builtin_return_address(0));
    if (!s) return nullptr;
    const GcQueuedState& q = g_gc_state_queue.front();
    std::memcpy(s->gp->snap, q.values, sizeof(q.values));
    std::memcpy(s->gp->when, q.when, sizeof(q.when));
    s->gp->stamp = q.stamp;
    s->changed = q.changed;
    s->compared = true;
    g_gc_state_queue.pop_front();
    return s;
}

void gc_fire_live_button(GCElementObj* element, GCElementObj* in, float ov, float nv) {
    if (nv == ov) return;
    {
        const GcHandler blk(&in->live_value);
        if (auto fn = reinterpret_cast<GcLiveValueFn>(gc_block_invoke(blk))) fn(blk, element, in, nv);
    }
    const bool was = ov > kAnalogPressedThreshold, now = nv > kAnalogPressedThreshold;
    if (was != now) {
        const GcHandler blk(&in->live_pressed);
        if (auto fn = reinterpret_cast<GcLiveFlagFn>(gc_block_invoke(blk))) fn(blk, element, in, now);
    }
    if ((ov > 0.0f) != (nv > 0.0f)) {
        const GcHandler blk(&in->live_touched);
        if (auto fn = reinterpret_cast<GcLiveFlagFn>(gc_block_invoke(blk))) fn(blk, element, in, nv > 0.0f);
    }
}

// From pump_virtual_gamepad, with the new values and their time already there to be read.
void gc_live_input_changed(const float* ov, const float* nv) {
    GCInputStateObj* in = g_gc_live.load(std::memory_order_acquire);
    if (!in) return;
    uint32_t changed = 0;
    for (int s = 0; s < kSlotPadBase; ++s) changed |= nv[s] != ov[s] ? 1u << s : 0u;
    for (int s = kSlotPadBase; s < kSlotCount; ++s) {
        changed |= nv[s] != ov[s] ? 1u << (kSlotPadBase + (s - kSlotPadBase) / 6) : 0u;
    }
    if (changed == 0) return;
    {
        std::lock_guard lock(g_gc_live_mtx);
        GcQueuedState& q = g_gc_state_queue.emplace_back();
        std::memcpy(q.values, nv, sizeof(q.values));
        for (int i = 0; i < kSlotCount; ++i) q.when[i] = g_gp_when_s[i].load(std::memory_order_relaxed);
        q.stamp = g_gp_shown_s.load(std::memory_order_acquire);
        q.changed = changed;
        while (static_cast<int64_t>(g_gc_state_queue.size()) > in->depth.load(std::memory_order_relaxed)) {
            // The one that goes had changes of its own: they are part of the next now.
            const uint32_t gone = g_gc_state_queue.front().changed;
            g_gc_state_queue.pop_front();
            if (!g_gc_state_queue.empty()) g_gc_state_queue.front().changed |= gone;
        }
    }
    for (int i = 0; i < kGcLiveElements; ++i) {
        if (!((changed >> i) & 1u)) continue;
        GCElementObj* e = gc_live_element(in->gp, i);
        if (i < kSlotPadBase) {
            gc_fire_live_button(e, e, ov[i], nv[i]);
        } else {
            const int base = kSlotPadBase + (i - kSlotPadBase) * 6;
            for (int k = 0; k < 4; ++k) gc_fire_live_button(e, e->parts[k], ov[base + k], nv[base + k]);
            for (int k = 4; k < 6; ++k) {
                if (nv[base + k] == ov[base + k]) continue;
                const GcHandler blk(&e->parts[k]->live_value);
                if (auto fn = reinterpret_cast<GcLiveValueFn>(gc_block_invoke(blk))) fn(blk, e, e->parts[k], nv[base + k]);
            }
            const GcHandler blk(&e->live_value);
            if (auto fn = reinterpret_cast<GcLivePointFn>(gc_block_invoke(blk))) fn(blk, e, e, nv[base + 4], nv[base + 5]);
        }
        const GcHandler blk(&in->changed_handler);
        if (auto fn = reinterpret_cast<GcLiveChangedFn>(gc_block_invoke(blk))) fn(blk, in, e);
    }
    const GcHandler blk(&in->state_handler);
    if (auto fn = reinterpret_cast<GcLiveStateFn>(gc_block_invoke(blk))) fn(blk, in);
}

bool gc_live_input_used() { return g_gc_live.load(std::memory_order_acquire) != nullptr; }

void* gc_controller_input(GCControllerObj*, objc::SEL) {
    if (GCInputStateObj* in = g_gc_live.load(std::memory_order_acquire)) return in;
    if (!g_vctrl || !g_cls_gc_live) return nullptr;
    static std::mutex s_mtx;
    std::lock_guard lock(s_mtx);
    GCInputStateObj* in = g_gc_live.load(std::memory_order_acquire);
    if (in) return in;
    in = gc_make_state(g_cls_gc_live, g_vctrl->gamepad);
    in->queue = darwin_dispatch_main_q;
    in->depth.store(1, std::memory_order_relaxed);
    g_gc_pad_read.store(true, std::memory_order_release);  // through GameController: see -extendedGamepad
    g_gc_live.store(in, std::memory_order_release);
    MLR_LOGI(kTag, "GameController: the game reads the pad through -[GCController input] (macOS 14)");
    return in;
}

// A set of the names an element goes by, or an empty one.
void* gc_name_set(const char* name) {
    std::vector<void*> names;
    if (name) names.push_back(framework_string_constant(name));
    return set_with(g_cls_nsset, names);
}

void register_gc_live_input(objc::ObjcClass* cls_ctrl, objc::ObjcClass* cls_elem, objc::ObjcClass* cls_btn,
                            objc::ObjcClass* cls_axis, objc::ObjcClass* cls_pad) {
    using objc::SEL;
    objc::ObjcClass* nsobj = objc::lookup_class("NSObject");
    g_cls_gc_list = objc::register_class("GCPhysicalInputElementCollection", nsobj, sizeof(GCElementListObj));
    g_cls_gc_state = objc::register_class("GCControllerInputState", nsobj, sizeof(GCInputStateObj));
    g_cls_gc_live = objc::register_class("GCControllerLiveInput", g_cls_gc_state, sizeof(GCInputStateObj));
    if (!g_cls_gc_list || !g_cls_gc_state || !g_cls_gc_live) {
        g_cls_gc_live = nullptr;
        MLR_LOGE(kTag, "GameController: the classes of -[GCController input] were not registered, it answers nil");
        return;
    }
    objc::set_pool_managed(g_cls_gc_state, true);  // handed out for the caller's pool: gc_free_state
    objc::add_protocols(g_cls_gc_list, {"NSFastEnumeration"});
    objc::add_protocols(g_cls_gc_state, {"GCDevicePhysicalInputState", "GCDevicePhysicalInputStateDiff"});
    objc::add_protocols(g_cls_gc_live, {"GCDevicePhysicalInput"});
    objc::add_protocols(cls_btn, {"GCPhysicalInputElement", "GCButtonElement", "GCLinearInput", "GCPressedStateInput",
                                  "GCTouchedStateInput"});
    objc::add_protocols(cls_axis, {"GCPhysicalInputElement", "GCAxisElement", "GCAxisInput"});
    objc::add_protocols(cls_pad, {"GCPhysicalInputElement", "GCDirectionPadElement", "GCAxis2DInput"});

    gc_method(cls_ctrl, "input", &gc_controller_input);

    // The collections. A name the pad does not have is nil, and so is no name at all (the constant of a newer system).
    objc::ObjcClass* l = g_cls_gc_list;
    gc_method(l, "count", [](GCElementListObj* c, SEL) -> uint64_t { return c ? static_cast<uint64_t>(c->count) : 0; });
    for (const char* sel : {"objectForKeyedSubscript:", "elementForAlias:"}) {
        gc_method(l, sel, [](GCElementListObj* c, SEL, void* name) -> void* {
            const void* e = nullptr;
            return c && name && cf_dict_get_value_if_present(c->by_name, name, &e) ? const_cast<void*>(e) : nullptr;
        });
    }
    gc_method(l, "elementEnumerator", [](GCElementListObj* c, SEL) -> void* {
        if (!c) return nullptr;
        void* a = cf_array_create(nullptr, const_cast<const void**>(reinterpret_cast<void**>(c->items)), c->count, nullptr);
        return fw_msg(objc::autorelease_made(static_cast<objc::ObjcObject*>(a)), "objectEnumerator");
    });
    gc_method(l, "countByEnumeratingWithState:objects:count:",
              [](GCElementListObj* c, SEL, FastEnumState* st, void**, size_t) -> size_t {
                  if (!c || !st || st->state != 0) return 0;
                  st->state = 1;
                  st->items = reinterpret_cast<void**>(c->items);
                  st->mutations = &g_no_mutations;
                  return static_cast<size_t>(c->count);
              });

    // The states, and the live input as one.
    objc::ObjcClass* s = g_cls_gc_state;
    gc_method(s, "elements", [](GCInputStateObj* i, SEL) -> void* { return i ? i->lists[0] : nullptr; });
    gc_method(s, "buttons", [](GCInputStateObj* i, SEL) -> void* { return i ? i->lists[1] : nullptr; });
    gc_method(s, "axes", [](GCInputStateObj* i, SEL) -> void* { return i ? i->lists[2] : nullptr; });
    gc_method(s, "switches", [](GCInputStateObj* i, SEL) -> void* { return i ? i->lists[3] : nullptr; });
    gc_method(s, "dpads", [](GCInputStateObj* i, SEL) -> void* { return i ? i->lists[4] : nullptr; });
    gc_method(s, "objectForKeyedSubscript:", [](GCInputStateObj* i, SEL, void* name) -> void* {
        const void* e = nullptr;
        return i && name && cf_dict_get_value_if_present(i->lists[0]->by_name, name, &e) ? const_cast<void*>(e) : nullptr;
    });
    gc_method(s, "device", [](GCInputStateObj*, SEL) -> void* { return g_vctrl; });
    gc_method(s, "lastEventTimestamp", [](GCInputStateObj* i, SEL) -> double { return gc_state_stamp(i); });
    gc_method(s, "lastEventLatency", [](GCInputStateObj*, SEL) -> double { return 0.0; });
    // GCDevicePhysicalInputElementChange: unknown -1, none 0, changed 1.
    gc_method(s, "changeForElement:", [](GCInputStateObj* i, SEL, GCElementObj* e) -> int64_t {
        if (!i || !e || !i->compared) return -1;
        for (int n = 0; n < kGcLiveElements; ++n) {
            // The element may come from another state, or from the live input.
            if (gc_live_element(i->gp, n)->kind == e->kind && gc_live_element(i->gp, n)->slot == e->slot) {
                return (i->changed >> n) & 1u;
            }
        }
        return -1;
    });
    gc_method(s, "changedElements", [](GCInputStateObj* i, SEL) -> void* {
        if (!i || !i->compared) return nullptr;
        std::vector<const void*> out;
        for (int n = 0; n < kGcLiveElements; ++n) {
            if ((i->changed >> n) & 1u) out.push_back(gc_live_element(i->gp, n));
        }
        void* a = cf_array_create(nullptr, out.data(), static_cast<long>(out.size()), nullptr);
        return fw_msg(objc::autorelease_made(static_cast<objc::ObjcObject*>(a)), "objectEnumerator");
    });
    gc_method(s, "inputStateForSpatialAccessoryAnchorTimestamp:", [](GCInputStateObj*, SEL, double) -> void* { return nullptr; });

    objc::ObjcClass* v = g_cls_gc_live;
    gc_method(v, "capture", &gc_capture_state);
    gc_method(v, "nextInputState", &gc_next_state);
    gc_method(v, "unmappedInput", [](GCInputStateObj* i, SEL) -> void* { return i; });  // the system remaps nothing here
    gc_method(v, "queue", [](GCInputStateObj* i, SEL) -> void* { return i ? i->queue : nullptr; });
    gc_method(v, "setQueue:", [](GCInputStateObj* i, SEL, void* q) {
        if (!i) return;
        i->queue = q;
        if (q && q != static_cast<void*>(darwin_dispatch_main_q)) {
            MLR_LOGW(kTag, "GameController: the input's queue %p ignored, handlers run on the main run loop", q);
        }
    });
    gc_method(v, "setElementValueDidChangeHandler:", [](GCInputStateObj* i, SEL, void* blk) {
        if (i) gc_set_handler(&i->changed_handler, blk, "elementValueDidChangeHandler", "input", kOnWholePad);
    });
    gc_method(v, "elementValueDidChangeHandler", [](GCInputStateObj* i, SEL) -> void* {
        return i ? __atomic_load_n(&i->changed_handler, __ATOMIC_ACQUIRE) : nullptr;
    });
    gc_method(v, "setInputStateAvailableHandler:", [](GCInputStateObj* i, SEL, void* blk) {
        if (i) gc_set_handler(&i->state_handler, blk, "inputStateAvailableHandler", "input", kOnWholePad);
    });
    gc_method(v, "inputStateAvailableHandler", [](GCInputStateObj* i, SEL) -> void* {
        return i ? __atomic_load_n(&i->state_handler, __ATOMIC_ACQUIRE) : nullptr;
    });
    gc_method(v, "inputStateQueueDepth", [](GCInputStateObj* i, SEL) -> int64_t { return i ? i->depth.load() : 0; });
    gc_method(v, "setInputStateQueueDepth:", [](GCInputStateObj* i, SEL, int64_t n) {
        if (i) i->depth.store(std::clamp<int64_t>(n, 1, kGcLiveDepth), std::memory_order_relaxed);
    });

    // What the elements answer besides their older methods.
    gc_method(cls_elem, "aliases", [](GCElementObj* e, SEL) -> void* { return gc_name_set(e ? e->input_name : nullptr); });
    gc_method(cls_elem, "sources", [](GCElementObj*, SEL) -> void* { return gc_name_set(nullptr); });
    gc_method(cls_elem, "canWrap", [](GCElementObj*, SEL) -> bool { return false; });
    for (const char* sel : {"lastValueTimestamp", "lastPressedStateTimestamp", "lastTouchedStateTimestamp"}) {
        gc_method(cls_elem, sel, [](GCElementObj* e, SEL) -> double { return gc_elem_when(e); });
    }
    for (const char* sel : {"lastValueLatency", "lastPressedStateLatency", "lastTouchedStateLatency"}) {
        gc_method(cls_elem, sel, [](GCElementObj*, SEL) -> double { return 0.0; });
    }
    gc_method(cls_elem, "setValueDidChangeHandler:", [](GCElementObj* e, SEL, void* blk) {
        if (e) gc_set_handler(&e->live_value, blk, "valueDidChangeHandler", e->name, kOnWholePad);
    });
    gc_method(cls_elem, "valueDidChangeHandler", [](GCElementObj* e, SEL) -> void* {
        return e ? __atomic_load_n(&e->live_value, __ATOMIC_ACQUIRE) : nullptr;
    });
    for (const char* sel : {"pressedInput", "touchedInput"}) {
        gc_method(cls_btn, sel, [](GCElementObj* e, SEL) -> void* { return e; });
    }
    gc_method(cls_btn, "forceInput", [](GCElementObj*, SEL) -> void* { return nullptr; });
    gc_method(cls_btn, "physicalExtents", [](GCElementObj*, SEL) -> void* { return nullptr; });
    gc_method(cls_btn, "setPressedDidChangeHandler:", [](GCElementObj* e, SEL, void* blk) {
        if (e) gc_set_handler(&e->live_pressed, blk, "pressedDidChangeHandler", e->name, kOnWholePad);
    });
    gc_method(cls_btn, "pressedDidChangeHandler", [](GCElementObj* e, SEL) -> void* {
        return e ? __atomic_load_n(&e->live_pressed, __ATOMIC_ACQUIRE) : nullptr;
    });
    gc_method(cls_btn, "setTouchedDidChangeHandler:", [](GCElementObj* e, SEL, void* blk) {
        if (e) gc_set_handler(&e->live_touched, blk, "touchedDidChangeHandler", e->name, kOnWholePad);
    });
    gc_method(cls_btn, "touchedDidChangeHandler", [](GCElementObj* e, SEL) -> void* {
        return e ? __atomic_load_n(&e->live_touched, __ATOMIC_ACQUIRE) : nullptr;
    });
    gc_method(cls_axis, "absoluteInput", [](GCElementObj* e, SEL) -> void* { return e; });
    gc_method(cls_axis, "relativeInput", [](GCElementObj*, SEL) -> void* { return nullptr; });
    gc_method(cls_pad, "xyAxes", [](GCElementObj* e, SEL) -> void* { return e; });
    gc_method(cls_pad, "value", [](GCElementObj* e, SEL) -> GcPoint {
        return e && e->parts[4] ? GcPoint{elem_value(e->parts[4]), elem_value(e->parts[5])} : GcPoint{0.0f, 0.0f};
    });
}

// GCInputBackLeftButton / GCInputBackRightButton (macOS 14.4): the names of a button on the back of a pad. The virtual pad
// has none, so the only thing that matters of them is that no element goes by them.
void* gc_input_back_left(int64_t position) {
    return framework_string_constant(position > 0 ? "Back Left Button 1" : "Back Left Button 0");
}
void* gc_input_back_right(int64_t position) {
    return framework_string_constant(position > 0 ? "Back Right Button 1" : "Back Right Button 0");
}
void register_gc_live_symbols(loader::SymbolResolver& resolver) {
    resolver.register_host_library_symbol("GameController", "_GCInputBackLeftButton", ::machlator::x86::host_fn(&gc_input_back_left));
    resolver.register_host_library_symbol("GameController", "_GCInputBackRightButton", ::machlator::x86::host_fn(&gc_input_back_right));
    for (const auto& [sym, name] : std::initializer_list<std::pair<const char*, const char*>>{
             {"_GCInputLeftPaddle", "Left Paddle"}, {"_GCInputRightPaddle", "Right Paddle"}}) {
        resolver.register_host_library_symbol("GameController", sym, new void*(framework_string_constant(name)));
    }
}

}  // namespace
