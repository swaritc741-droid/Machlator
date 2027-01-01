// Part of libcxx_bridge.cpp: error categories, std::system_error and std::filesystem::filesystem_error as a game built with
// Apple's headers sees them. Included there, inside namespace machlator::darwin and its anonymous namespace.
//
// Two things differ from the NDK's libc++:
//  * the numbers. std::errc in the game's code holds Darwin's errno values (directory_not_empty 66, not Linux's 39), so
//    every code handed to it is a Darwin one, and its text is found by that number;
//  * error_category::message() returns a std::string, whose layout is Apple's in the game and the NDK's here. A category
//    of the game's own (asio, OpenSSL wrappers) was read as an NDK string by the NDK's std::system_error constructors.

struct DarwinErrorCode {
    int val;
    const std::error_category* cat;
};

// std::error_category with the vtable of Apple's: the order of the declarations is that of <system_error>.
class GuestErrorCategory {
public:
    explicit GuestErrorCategory(bool system) : system_(system) {}
    virtual ~GuestErrorCategory() = default;
    virtual const char* name() const noexcept { return system_ ? "system" : "generic"; }
    virtual std::error_condition default_error_condition(int ev) const noexcept;
    virtual bool equivalent(int code, const std::error_condition& condition) const noexcept {
        return default_error_condition(code) == condition;
    }
    virtual bool equivalent(const std::error_code& code, int condition) const noexcept {
        return &code.category() == as_std() && code.value() == condition;
    }
    virtual DarwinString message(int ev) const {
        const std::string text = ev > kDarwinELAST ? std::string("unspecified ") + name() + "_category error"
                                                   : std::string(darwin_strerror(ev));
        DarwinString out;
        out.init_empty();
        out.assign_bytes(text.data(), text.size());
        return out;
    }
    const std::error_category* as_std() const { return reinterpret_cast<const std::error_category*>(this); }

private:
    bool system_;
};

// Never destroyed: the game's static objects may ask after main().
const std::error_category* guest_generic_category() {
    static const auto* const c = new GuestErrorCategory(false);
    x86::note_virtual(c, &GuestErrorCategory::message);
    return c->as_std();
}
const std::error_category* guest_system_category() {
    static const auto* const c = new GuestErrorCategory(true);
    return c->as_std();
}

std::error_condition GuestErrorCategory::default_error_condition(int ev) const noexcept {
    return {ev, system_ && ev <= kDarwinELAST ? *guest_generic_category() : *as_std()};
}

// The categories the NDK's own objects carry (std::future_error, std::ios_base::failure): their strings are the NDK's.
bool is_host_category(const std::error_category* c) {
    return c == &std::future_category() || c == &std::iostream_category() || c == &std::system_category() ||
           c == &std::generic_category();
}

std::string error_text(const DarwinErrorCode& ec) {
    if (!ec.cat) return darwin_strerror(ec.val);
    if (is_host_category(ec.cat)) return ec.cat->message(ec.val);
    using Message = DarwinString (*)(const void*, int);
    constexpr size_t kMessageSlot = 6;  // after D1, D0, name, default_error_condition and the two equivalent()
    DarwinString s = x86::callable((*reinterpret_cast<const Message* const*>(ec.cat))[kMessageSlot])(ec.cat, ec.val);
    std::string out(s.data(), s.size());
    s.destroy();
    return out;
}

DarwinString d_error_code_message(const DarwinErrorCode* ec) {  // error_condition's too: the same two members
    const std::string text = error_text(*ec);
    DarwinString out;
    out.init_empty();
    out.assign_bytes(text.data(), text.size());
    return out;
}

// What std::system_error's constructors make of the caller's text: "<what>: <message>".
std::string system_error_text(const DarwinErrorCode& ec, std::string what) {
    if (ec.val == 0) return what;
    if (!what.empty()) what += ": ";
    return what + error_text(ec);
}
// The object is the NDK's (same members as Apple's); made with an empty code, or it would ask the category itself.
void set_code(std::system_error& e, const DarwinErrorCode& ec) {
    const_cast<std::error_code&>(e.code()) = std::error_code(ec.val, ec.cat ? *ec.cat : *guest_generic_category());
}
void* make_system_error(void* self, const DarwinErrorCode& ec, std::string what) {
    set_code(*new (self) std::system_error(std::error_code(), system_error_text(ec, std::move(what))), ec);
    return self;
}
void* d_system_error_ec(void* self, DarwinErrorCode ec) { return make_system_error(self, ec, {}); }
void* d_system_error_ec_cstr(void* self, DarwinErrorCode ec, const char* what) { return make_system_error(self, ec, what); }
void* d_system_error_ec_str(void* self, DarwinErrorCode ec, const DarwinString* what) {
    return make_system_error(self, ec, std::string(what->data(), what->size()));
}
void* d_system_error_int(void* self, int ev, const std::error_category* cat) { return make_system_error(self, {ev, cat}, {}); }
void* d_system_error_int_cstr(void* self, int ev, const std::error_category* cat, const char* what) {
    return make_system_error(self, {ev, cat}, what);
}
void* d_system_error_int_str(void* self, int ev, const std::error_category* cat, const DarwinString* what) {
    return make_system_error(self, {ev, cat}, std::string(what->data(), what->size()));
}

// std::__throw_system_error, for the game and for what the bridge does in its place. `ev` is Darwin's.
[[noreturn]] void d_throw_system_error(int ev, const char* what) {
    const DarwinErrorCode ec{ev, guest_system_category()};
    std::system_error e(std::error_code(), system_error_text(ec, what ? what : ""));
    set_code(e, ec);
    throw e;
}

// filesystem_error: system_error and a shared_ptr to the two paths and the whole text. The game reads path1() / path2()
// and copies the object inline, so the members are Apple's.
struct FsErrorStorage {
    DarwinPath p1, p2;
    DarwinString what;
    FsErrorStorage() {
        p1.pn.init_empty();
        p2.pn.init_empty();
        what.init_empty();
    }
    ~FsErrorStorage() {
        p1.pn.destroy();
        p2.pn.destroy();
        what.destroy();
    }
};
class DarwinFilesystemError : public std::system_error {
public:
    DarwinFilesystemError(const DarwinErrorCode& ec, std::string where, const DarwinPath* p1, const DarwinPath* p2)
        : std::system_error(std::error_code(), system_error_text(ec, std::move(where))),
          storage(std::make_shared<FsErrorStorage>()) {
        set_code(*this, ec);
        if (p1) storage->p1.pn.assign_bytes(p1->pn.data(), p1->pn.size());
        if (p2) storage->p2.pn.assign_bytes(p2->pn.data(), p2->pn.size());
        create_what(p2 ? 2 : p1 ? 1 : 0);
    }
    const char* what() const noexcept override { return storage->what.data(); }
    void create_what(int paths) {
        std::string text = std::string("filesystem error: ") + std::system_error::what();
        if (paths > 0) text += " [" + std::string(storage->p1.pn.data(), storage->p1.pn.size()) + "]";
        if (paths > 1) text += " [" + std::string(storage->p2.pn.data(), storage->p2.pn.size()) + "]";
        storage->what.assign_bytes(text.data(), text.size());
    }

    std::shared_ptr<FsErrorStorage> storage;
};
static_assert(sizeof(DarwinFilesystemError) == 48, "filesystem_error: system_error 32, shared_ptr 16");

void d_fs_error_create_what(DarwinFilesystemError* self, int paths) { self->create_what(paths); }
void* d_fs_error_dtor(DarwinFilesystemError* self) {
    self->DarwinFilesystemError::~DarwinFilesystemError();
    return self;
}
// The vtable group of the class, as __ZTV names it: two words before what an object points to.
void* fs_error_vtable() {
    static const auto* const e = new DarwinFilesystemError({0, guest_system_category()}, {}, nullptr, nullptr);
    return *reinterpret_cast<void** const*>(e) - 2;
}

// What an operation on the host's files came to, as the game's libc++ would say it: errno values are generic_category's.
DarwinErrorCode darwin_code(const std::error_code& lec) {
    if (!lec) return {0, guest_system_category()};
    if (lec.category() == std::generic_category() || lec.category() == std::system_category()) {
        return {linux_errno_to_darwin(lec.value()), guest_generic_category()};
    }
    return {lec.value(), &lec.category()};
}

// Into the caller's error_code, or thrown when the game used the form without one.
void fs_write_ec(DarwinErrorCode* ec, const std::error_code& lec, const char* op, const DarwinPath* p1 = nullptr,
                 const DarwinPath* p2 = nullptr) {
    const DarwinErrorCode code = darwin_code(lec);
    if (ec) {
        *ec = code;
    } else if (lec) {
        throw DarwinFilesystemError(code, std::string("in ") + op, p1, p2);
    }
}

template <typename Reg>
void register_libcxx_errors(const Reg& reg) {
    reg("__ZNSt3__115system_categoryEv", &guest_system_category);
    reg("__ZNSt3__116generic_categoryEv", &guest_generic_category);
    reg("__ZNSt3__120__throw_system_errorEiPKc", &d_throw_system_error);
    reg("__ZNKSt3__110error_code7messageEv", &d_error_code_message);
    reg("__ZNKSt3__115error_condition7messageEv", &d_error_code_message);
    const std::string str = "RKNS_12basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEE";
    for (const char* ctor : {"C1", "C2"}) {
        const std::string by_code = std::string("__ZNSt3__112system_error") + ctor + "ENS_10error_codeE";
        const std::string by_int = std::string("__ZNSt3__112system_error") + ctor + "EiRKNS_14error_categoryE";
        reg(by_code.c_str(), &d_system_error_ec);
        reg((by_code + "PKc").c_str(), &d_system_error_ec_cstr);
        reg((by_code + str).c_str(), &d_system_error_ec_str);
        reg(by_int.c_str(), &d_system_error_int);
        reg((by_int + "PKc").c_str(), &d_system_error_int_cstr);
        reg((by_int + str).c_str(), &d_system_error_int_str);
    }
    const std::string fs_error = "NSt3__14__fs10filesystem16filesystem_error";
    reg(("__ZTI" + fs_error + "E").c_str(), const_cast<std::type_info*>(&typeid(DarwinFilesystemError)));
    reg(("__ZTV" + fs_error + "E").c_str(), fs_error_vtable());
    reg(("__Z" + fs_error + "D1Ev").c_str(), &d_fs_error_dtor);
    reg(("__Z" + fs_error + "D2Ev").c_str(), &d_fs_error_dtor);
    reg(("__Z" + fs_error + "13__create_whatEi").c_str(), &d_fs_error_create_what);
}
