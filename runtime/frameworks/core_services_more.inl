// Carbon's event loop, Apple events and the last names of CoreFoundation and libSystem that programs written over the
// system's C layer ask for (included by core_foundation_more.inl, inside its namespaces). Sleeping Dogs, 2026-12-30.

// ---- the event loop of a program that turns it itself. An event of Carbon's is an NSEvent here, and sending it to the
// dispatcher is -[NSApplication sendEvent:], where a Mac's dispatcher takes it too.
void* the_application() { return msg(objc::lookup_class("NSApplication"), "sharedApplication"); }

int32_t receive_next_event(uint64_t kinds, const void*, double timeout, uint8_t take, void** event) {
    constexpr int32_t kTimedOut = -9875;  // eventLoopTimedOutErr
    if (event) *event = nullptr;
    const double wait = timeout < 0 ? 3600.0 : timeout;  // kEventDurationForever: the caller asks again
    if (!on_main_thread() || kinds) {  // events of some kinds only: none is known by Carbon's numbers here
        if (wait > 0) run_in_mode(kDefaultMode, wait, true);
        return kTimedOut;
    }
    void* const until = wait > 0 ? msg(objc::lookup_class("NSDate"), "dateWithTimeIntervalSinceNow:", wait) : nullptr;
    void* const next = msg(the_application(), "nextEventMatchingMask:untilDate:inMode:dequeue:", ~uint64_t{0}, until,
                           static_cast<void*>(nullptr), take != 0);
    if (!next) return kTimedOut;
    if (event) *event = kept(next);
    return 0;
}

// EventLoopTimer: seconds from now, and between two calls (0: once); kEventDurationForever is a negative number.
double event_time(double from_now) { return cf_absolute_now() + (from_now < 0 ? 1.0e10 : from_now); }
int32_t install_loop_timer(void* loop, double first, double between, void (*callout)(void* timer, void* data), void* data, void** out) {
    if (!loop || !callout) return -50;  // paramErr
    CfTimerContext ctx{};
    ctx.info = data;
    void* const timer = compat_cf_runloop_timer_create(nullptr, event_time(first), between > 0 ? between : 0, 0, 0, callout, &ctx);
    compat_cf_runloop_add_timer(loop, timer, nullptr);
    if (out) *out = timer;
    return 0;
}

struct Point {
    double x, y;
};
int32_t mouse_position(uint32_t, void*, Point* out) {  // from the screen's upper left corner
    if (!out) return -50;
    static const auto s_make = reinterpret_cast<void* (*)(void*)>(g_resolver->find("CoreGraphics", "_CGEventCreate"));
    static const auto s_where = reinterpret_cast<Point (*)(void*)>(g_resolver->find("CoreGraphics", "_CGEventGetLocation"));
    void* const now = s_make && s_where ? s_make(nullptr) : nullptr;
    *out = now ? s_where(now) : Point{0, 0};
    if (now) objc::release_object(static_cast<objc::ObjcObject*>(now));
    return 0;
}

void register_event_loop(auto& reg) {
    const char* const carbon = "Carbon";
    reg(carbon, "_ReceiveNextEvent", &receive_next_event);
    reg(carbon, "_RetainEvent", +[](void* event) -> void* { return kept(event); });
    reg(carbon, "_ReleaseEvent", +[](void* event) {
        if (event) objc::release_object(static_cast<objc::ObjcObject*>(event));
    });
    reg(carbon, "_GetEventTime", +[](void* event) -> double { return event ? msg<double>(event, "timestamp") : 0.0; });
    reg(carbon, "_SendEventToEventTarget", +[](void* event, void*) -> int32_t {
        if (!event) return -50;
        msg<void>(the_application(), "sendEvent:", event);
        return 0;
    });
    reg(carbon, "_GetMainEventLoop", +[]() -> void* { return g_main_rl; });
    reg(carbon, "_GetCurrentEventLoop", +[]() -> void* { return current_run_loop(); });
    reg(carbon, "_InstallEventLoopTimer", &install_loop_timer);
    reg(carbon, "_RemoveEventLoopTimer", +[](void* timer) -> int32_t {
        if (!timer) return -50;
        compat_cf_runloop_timer_invalidate(timer);
        objc::release_object(static_cast<objc::ObjcObject*>(timer));
        return 0;
    });
    reg(carbon, "_SetEventLoopTimerNextFireTime", +[](void* timer, double from_now) -> int32_t {
        if (!timer) return -50;
        compat_cf_runloop_timer_set_next(timer, event_time(from_now));
        return 0;
    });
    reg(carbon, "_HIGetMousePosition", &mouse_position);
}

// ---- Apple events: a value with its kind. None is sent, there is no other program.
#pragma pack(push, 2)
struct Desc {  // AEDesc
    uint32_t type;
    std::string* bytes;
};
#pragma pack(pop)
constexpr uint32_t kNullDesc = 0x6e756c6c;  // 'null'
constexpr int16_t kDescNotFound = -1701, kNoSuchProcess = -600, kCannotCoerce = -1700;
int16_t make_desc(uint32_t type, const void* data, long size, Desc* out) {
    if (!out || size < 0) return -50;
    out->type = type;
    out->bytes = data && size ? new std::string(static_cast<const char*>(data), static_cast<size_t>(size)) : nullptr;
    return 0;
}
void register_apple_events(auto& reg) {
    const char* const cs = "CoreServices";
    reg(cs, "_AECreateDesc", &make_desc);
    reg(cs, "_AEDisposeDesc", +[](Desc* d) -> int16_t {
        if (!d) return -50;
        delete d->bytes;
        *d = {kNullDesc, nullptr};
        return 0;
    });
    reg(cs, "_AEGetDescDataSize", +[](const Desc* d) -> long { return d && d->bytes ? static_cast<long>(d->bytes->size()) : 0; });
    reg(cs, "_AEGetDescData", +[](const Desc* d, void* to, long room) -> int16_t {
        if (!d || room < 0 || (room && !to)) return -50;
        if (d->bytes) std::memcpy(to, d->bytes->data(), std::min(d->bytes->size(), static_cast<size_t>(room)));
        return 0;
    });
    reg(cs, "_AECoerceDesc", +[](const Desc* d, uint32_t type, Desc* out) -> int16_t {
        if (!d || !out) return -50;
        if (d->type != type) {
            *out = {kNullDesc, nullptr};
            return kCannotCoerce;
        }
        return make_desc(type, d->bytes ? d->bytes->data() : nullptr, d->bytes ? static_cast<long>(d->bytes->size()) : 0, out);
    });
    reg(cs, "_AECreateAppleEvent", +[](uint32_t, uint32_t, const Desc*, int16_t, int32_t, Desc* out) -> int16_t {
        if (out) *out = {kNullDesc, nullptr};
        return kNoSuchProcess;
    });
    reg(cs, "_AEPutParamPtr", +[](Desc*, uint32_t, uint32_t, const void*, long) -> int16_t { return kDescNotFound; });
}

// ---- encodings by their other names
constexpr uint32_t kNoEncoding = 0xffffffff;  // kCFStringEncodingInvalidId
constexpr struct {
    const char* iana;
    uint32_t page, encoding;  // of Windows, of CoreFoundation
} kEncodings[] = {{"utf-8", 65001, 0x08000100},     {"us-ascii", 20127, 0x0600},   {"iso-8859-1", 28591, 0x0201},   {"windows-1252", 1252, 0x0500},
                  {"windows-1250", 1250, 0x0501},   {"windows-1251", 1251, 0x0502}, {"windows-1253", 1253, 0x0503}, {"windows-1254", 1254, 0x0504},
                  {"windows-1255", 1255, 0x0505},   {"windows-1256", 1256, 0x0506}, {"windows-1257", 1257, 0x0507}, {"windows-1258", 1258, 0x0508},
                  {"iso-8859-2", 28592, 0x0202},    {"iso-8859-5", 28595, 0x0205},  {"iso-8859-15", 28605, 0x020F}, {"utf-16le", 1200, 0x14000100},
                  {"utf-16be", 1201, 0x10000100},   {"utf-16", 0, 0x0100},          {"utf-32", 0, 0x0c000100},      {"macintosh", 10000, 0},
                  {"shift_jis", 932, 0x0420},       {"gbk", 936, 0x0421},           {"euc-kr", 949, 0x0422},        {"big5", 950, 0x0423}};

void register_names(auto& reg) {
    const char* const cf = "CoreFoundation";
    const char* const cs = "CoreServices";
    const char* const sys = "libSystem.B.dylib";
    for (const char* name : {"_CFArrayCreateCopy", "_CFDictionaryCreateCopy"}) {
        reg(cf, name, +[](void*, const void* from) -> void* { return from ? msg(from, "mutableCopy") : nullptr; });
    }
    reg(cf, "_CFDictionaryGetCountOfKey", +[](const void* d, const void* key) -> long { return d && key && msg(d, "objectForKey:", key) ? 1 : 0; });
    reg(cf, "_CFStringGetDoubleValue", +[](const void* s) -> double { return s ? msg<double>(s, "doubleValue") : 0.0; });
    reg(cf, "_CFStringGetIntValue", +[](const void* s) -> int32_t { return s ? msg<int32_t>(s, "intValue") : 0; });
    reg(cf, "_CFStringConvertIANACharSetNameToEncoding", +[](const void* name) -> uint32_t {
        const std::string n = text_of(name);
        for (const auto& e : kEncodings) {
            if (strcasecmp(n.c_str(), e.iana) == 0) return e.encoding;
        }
        return kNoEncoding;
    });
    reg(cf, "_CFStringConvertWindowsCodepageToEncoding", +[](uint32_t page) -> uint32_t {
        for (const auto& e : kEncodings) {
            if (page && e.page == page) return e.encoding;
        }
        return kNoEncoding;
    });
    reg(cf, "_CFAttributedStringCreate", +[](void*, const void* s, const void* attributes) -> void* {
        return s ? msg(msg(objc::lookup_class("NSAttributedString"), "alloc"), "initWithString:attributes:", s, attributes) : nullptr;
    });
    reg(cf, "_CFBundleCopyLocalizationsForPreferences", +[](void* list, void* preferences) -> void* {
        return list ? kept(msg(objc::lookup_class("NSBundle"), "preferredLocalizationsFromArray:forPreferences:", list, preferences)) : nullptr;
    });
    reg(cf, "_CFBundleCopyLocalizedString", +[](void* bundle, const void* key, const void* value, const void* table) -> void* {
        const bool plugin = [bundle] {
            std::lock_guard lock(g_plugin_mtx);
            return plugin_of(bundle) != nullptr;
        }();
        return kept(msg(plugin ? main_bundle() : bundle, "localizedStringForKey:value:table:", key, value, table));
    });
    reg(cf, "_CFRunLoopGetNextTimerFireDate", +[](void*, void*) -> double { return 0.0; });
    reg(cf, "_CFRunLoopTimerGetContext", +[](void* timer, CfTimerContext* out) {
        if (!out) return;
        *out = {};
        if (timer && objc::object_class(timer) == cf_timer_class()) out->info = static_cast<CfTimerObj*>(timer)->info;
    });
    reg(cf, "_CFURLCreateCopyAppendingPathExtension",
        +[](void*, void* url, const void* end) -> void* { return url && end ? kept(msg(url, "URLByAppendingPathExtension:", end)) : nullptr; });
    reg(cf, "_CFURLCreateCopyDeletingPathExtension",
        +[](void*, void* url) -> void* { return url ? kept(msg(url, "URLByDeletingPathExtension")) : nullptr; });
    reg(cf, "_CFURLCreateData", +[](void*, void* url, uint32_t, uint8_t) -> void* { return url ? data_of(text_of(msg(url, "absoluteString"))) : nullptr; });
    reg(cf, "_CFURLHasDirectoryPath", +[](void* url) -> uint8_t { return url && text_of(msg(url, "path")).ends_with('/'); });

    reg(cs, "_CSCopyUserName", +[](uint8_t) -> void* {
        const auto user = reinterpret_cast<void* (*)()>(g_resolver->find("Foundation", "_NSUserName"));
        return user ? kept(user()) : cf_make_string("player");
    });
    constexpr int32_t kDenied = -5000, kNoVolume = -35;
    reg(cs, "_FSCopyObjectAsync", +[](void*, const void*, const void*, const void*, uint32_t, void*, double, void*) -> int32_t { return kDenied; });
    reg(cs, "_FSFileOperationCreate", +[](void*) -> void* { return nullptr; });
    reg(cs, "_FSFileOperationScheduleWithRunLoop", +[](void*, void*, void*) -> int32_t { return -50; });
    reg(cs, "_FSExchangeObjects", +[](const void*, const void*) -> int32_t { return kDenied; });
    reg(cs, "_FSGetVolumeParms", +[](int16_t, void*, uint64_t) -> int32_t { return kNoVolume; });
    reg(cs, "_FSNewAlias", +[](const void*, const void*, void** out) -> int32_t {
        if (out) *out = nullptr;
        return kDenied;
    });
    reg(cs, "_FSSetCatalogInfo", +[](const void*, uint32_t, const void*) -> int32_t { return 0; });
    reg("ForceFeedback", "_FFDeviceEscape", +[](void*, void*) -> int32_t { return static_cast<int32_t>(0x80000001); });  // FFERR_UNSUPPORTED
    reg("AudioUnit", "_AudioUnitReset", +[](void*, uint32_t, uint32_t) -> int32_t { return 0; });
    reg("Security", "_SecRequirementCreateWithData", +[](const void*, uint32_t, void** out) -> int32_t {
        if (out) *out = nullptr;
        return -67072;  // errSecCSUnimplemented
    });

    reg(sys, "_OSSpinLockTry", +[](std::atomic<int32_t>* lock) -> bool {
        int32_t free = 0;
        return lock && lock->compare_exchange_strong(free, 1, std::memory_order_acquire);
    });
    reg(sys, "___signbitf", +[](float x) -> int32_t { return std::signbit(x); });
    reg(sys, "___signbitd", +[](double x) -> int32_t { return std::signbit(x); });
    reg(sys, "_gcvt", +[](double x, int32_t digits, char* to) -> char* {
        if (to) std::sprintf(to, "%.*g", std::clamp(digits, 1, 40), x);
        return to;
    });
    struct Arch {  // NXArchInfo
        const char* name;
        int32_t type, subtype, byte_order;
        const char* description;
    };
    reg(sys, "_NXGetLocalArchInfo", +[]() -> const void* {
        static const Arch s_intel{"x86_64", 0x01000007, 3, 1, "Intel x86-64"}, s_arm{"arm64", 0x0100000c, 2, 1, "ARM64"};
        return x86::active() ? &s_intel : &s_arm;
    });
}
