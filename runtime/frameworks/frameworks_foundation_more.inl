// Part of frameworks_core.cpp (after frameworks_app_extra.inl, in namespace machlator::frameworks): Foundation beyond the
// extras: sets, enumeration with blocks and for-in over dictionaries, more of NSString, NSData, NSFileManager, NSURL and
// NSBundle, timers and threads made with a block, delayed and main-thread performs, NSInputStream and NSURLSession.
// Registered with the extras (register_foundation_extras).
//
// Found with the AppKit windows two programs open before their game (the launcher of a native Fallout: New Vegas port and
// the standalone Path of Exile's updater, 0.3.98 logs); nothing here is theirs alone. A method is added only where its class
// and the classes above it have none of that name yet: what the runtime answered before stays as it was.

extern "C" char*** darwin_NSGetArgv();
extern "C" void* mlr_fw_set_with_objects(void*, const char*, void*, ...);
#if defined(__aarch64__)
// +setWithObjects: takes its objects as Darwin's anonymous arguments, on the stack (see compat_fw_arr_with_objects).
__asm__(".text\n"
        ".globl mlr_fw_set_with_objects\n"
        ".type mlr_fw_set_with_objects, %function\n"
        ".p2align 2\nmlr_fw_set_with_objects:\n"
        "    mov x3, sp\n"
        "    b mlr_fw_set_with_objects_impl\n"
        ".size mlr_fw_set_with_objects, .-mlr_fw_set_with_objects\n");
#endif

namespace {

struct NsRange {
    uint64_t location, length;
};
constexpr uint64_t kNsNotFound = static_cast<uint64_t>(INT64_MAX);
struct FastEnumState {
    unsigned long state;
    void** items;
    unsigned long* mutations;
    unsigned long extra[5];
};
unsigned long g_no_mutations = 1;

// A block's invoke with a result (invoke_block of frameworks_app_extra.inl has none).
template <typename R, typename... A>
R call_block(void* blk, A... args) {
    void* fn = *reinterpret_cast<void**>(static_cast<uint8_t*>(blk) + 0x10);
    return ::machlator::x86::callable(reinterpret_cast<R (*)(void*, A...)>(fn))(blk, args...);
}
bool chain_has(const objc::ObjcClass* cls, const char* sel) { return objc::method_of_class(cls, sel) != nullptr; }
// Only where nothing answers yet.
void add_method(objc::ObjcClass* cls, const char* sel, objc::IMP imp) {
    if (cls && !chain_has(cls, sel)) objc::register_method(cls, sel, imp);
}
void add_class_method(objc::ObjcClass* cls, const char* sel, objc::IMP imp) {
    if (cls && !chain_has(cls->isa, sel)) objc::register_class_method(cls, sel, imp);
}

CFArrayObj* new_owning_array() { return static_cast<CFArrayObj*>(make_owning_array(new_array())); }
void* new_date_at_unix(double unix_seconds) {
    objc::ObjcClass* c = objc::lookup_class("NSDate");
    if (!c) return nullptr;
    auto* d = static_cast<NSDateObj*>(objc::alloc_object(c, sizeof(NSDateObj)));
    d->abs_time = unix_seconds - kReferenceDateUnix;
    return objc::autorelease_object(d);
}

// =====================================================================================================================
// Strings: UTF-16 positions, as NSString counts them
// =====================================================================================================================
char16_t fold16(char16_t c) {
    if (c < 0x80) return c >= 'A' && c <= 'Z' ? static_cast<char16_t>(c + 32) : c;
    return static_cast<char16_t>(std::towlower(c));
}
void* text16(const std::u16string& s) { return new_text(utf16_to_utf8(s.data(), s.size())); }
NsRange clamp_range(NsRange r, size_t n) {
    const uint64_t at = std::min<uint64_t>(r.location, n);
    return {at, std::min<uint64_t>(r.length, n - at)};
}
constexpr uint64_t kCaseInsensitive = 1, kLiteral = 2, kBackwards = 4, kAnchored = 8, kNumeric = 64;
NsRange find16(const std::u16string& h, const std::u16string& n, uint64_t opts, NsRange in) {
    in = clamp_range(in, h.size());
    const size_t start = in.location, end = in.location + in.length;
    if (n.empty() || n.size() > end - start) return {kNsNotFound, 0};
    const bool ci = opts & kCaseInsensitive;
    const auto at = [&](size_t i) {
        for (size_t k = 0; k < n.size(); ++k) {
            if (ci ? fold16(h[i + k]) != fold16(n[k]) : h[i + k] != n[k]) return false;
        }
        return true;
    };
    if (opts & kAnchored) {
        const size_t i = (opts & kBackwards) ? end - n.size() : start;
        return at(i) ? NsRange{i, n.size()} : NsRange{kNsNotFound, 0};
    }
    if (opts & kBackwards) {
        for (size_t i = end - n.size() + 1; i-- > start;) {
            if (at(i)) return {i, n.size()};
        }
    } else {
        for (size_t i = start; i + n.size() <= end; ++i) {
            if (at(i)) return {i, n.size()};
        }
    }
    return {kNsNotFound, 0};
}
bool digit16(char16_t c) { return c >= '0' && c <= '9'; }
// -compare:options: with NSCaseInsensitiveSearch and NSNumericSearch ("file9" before "file10").
int compare16(const std::u16string& a, const std::u16string& b, uint64_t opts) {
    const bool ci = opts & kCaseInsensitive, numeric = opts & kNumeric;
    size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        if (numeric && digit16(a[i]) && digit16(b[j])) {
            size_t ie = i, je = j;
            while (ie < a.size() && digit16(a[ie])) ++ie;
            while (je < b.size() && digit16(b[je])) ++je;
            size_t is = i, js = j;
            while (is + 1 < ie && a[is] == '0') ++is;
            while (js + 1 < je && b[js] == '0') ++js;
            if (ie - is != je - js) return ie - is < je - js ? -1 : 1;
            for (; is < ie; ++is, ++js) {
                if (a[is] != b[js]) return a[is] < b[js] ? -1 : 1;
            }
            i = ie;
            j = je;
            continue;
        }
        const char16_t x = ci ? fold16(a[i]) : a[i], y = ci ? fold16(b[j]) : b[j];
        if (x != y) return x < y ? -1 : 1;
        ++i;
        ++j;
    }
    if (i < a.size()) return 1;
    return j < b.size() ? -1 : 0;
}
bool in_set(const CharSetObj* set, char16_t c) { return set && set->has(c); }
// The method a class chain answers `sel` with (the class's own methods first).
void* find_imp(const objc::ObjcClass* c, objc::SEL sel) { return objc::method_of_class(c, sel); }

// =====================================================================================================================
// Files, by the game's paths
// =====================================================================================================================
// A path object (NSString path, file URL, NSURL) as the host path it is served from.
std::string host_of(const void* path_obj) { return darwin::remap_darwin_path(host_path(path_obj).c_str()); }
bool is_web(const std::string& t) { return t.rfind("http://", 0) == 0 || t.rfind("https://", 0) == 0; }
// Cocoa's codes: 4 / 260 no such file, 257 / 513 no permission, 640 disk full, 516 exists, 512 / 256 other.
int64_t cocoa_code(int err, bool writing) {
    switch (err) {
        case ENOENT: case ENOTDIR: return writing ? 4 : 260;
        case EACCES: case EPERM: case EROFS: return writing ? 513 : 257;
        case ENOSPC: case EDQUOT: return 640;
        case EEXIST: return 516;
        default: return writing ? 512 : 256;
    }
}
// What the file or http(s) URL holds. A network game's file is fetched first (read_whole_file).
bool read_location(const void* where, std::vector<uint8_t>* out, void** error) {
    if (error) *error = nullptr;
    const std::string t = host_path(where);
    if (is_web(t)) {
        HostHttpRequest req;
        req.url = t;
        HostHttpResponse resp;
        perform_host_request(req, resp);
        if (resp.error == 0 && resp.status < 400) {
            *out = std::move(resp.body);
            return true;
        }
        set_cocoa_error(error, 256, "The file couldn\xE2\x80\x99t be opened: " + (resp.error ? resp.message : "HTTP " + std::to_string(resp.status)));
        return false;
    }
    errno = 0;
    const std::string host = host_of(where);
    // Once per path and outside the game's bundle: where a game keeps what it writes (saves, settings) is not seen
    // otherwise, these reads bypass the logged open() (Death Stranding's saves, 0.4.25 log).
    static std::atomic<uint32_t> s_logged{0};
    const bool note = host.find(".app/") == std::string::npos && s_logged.load(std::memory_order_relaxed) < 200;
    if (read_whole_file(host, out, size_t{4} << 30)) {
        if (note && log_first_time(("nsread:" + host).c_str())) {
            s_logged.fetch_add(1, std::memory_order_relaxed);
            MLR_LOGI(kTag, "Foundation read %s: %zu bytes (logged once per path)", host.c_str(), out->size());
        }
        return true;
    }
    const int e = errno ? errno : ENOENT;
    if (note && log_first_time(("nsreadfail:" + host).c_str())) {
        s_logged.fetch_add(1, std::memory_order_relaxed);
        MLR_LOGI(kTag, "Foundation read %s failed: %s (logged once per path)", host.c_str(), std::strerror(e));
    }
    set_cocoa_error(error, cocoa_code(e, false), "The file \xE2\x80\x9C" + t + "\xE2\x80\x9D couldn\xE2\x80\x99t be opened: " + std::strerror(e));
    return false;
}
bool write_location(const void* where, const void* data, size_t n, bool atomic, void** error) {
    if (error) *error = nullptr;
    const std::string host = host_of(where);
    darwin::note_host_path_changed(host);
    bool ok = false;
    int e = 0;
    if (atomic) {
        ok = write_file_whole(host, std::string(static_cast<const char*>(data), n));
        e = ok ? 0 : (errno ? errno : EIO);
    } else if (std::FILE* f = std::fopen(host.c_str(), "wb")) {
        ok = std::fwrite(data, 1, n, f) == n;
        ok = std::fclose(f) == 0 && ok;
        e = ok ? 0 : errno;
    } else {
        e = errno;
    }
    if (!ok) set_cocoa_error(error, cocoa_code(e, true), "The file \xE2\x80\x9C" + host_path(where) + "\xE2\x80\x9D couldn\xE2\x80\x99t be saved: " + std::strerror(e));
    // Once per path: a game's saves are written here, past the logged open().
    if (!ok) {
        MLR_LOGW(kTag, "Foundation write %s (%zu bytes) failed: %s", host.c_str(), n, std::strerror(e));
    } else if (log_first_time(("nswrite:" + host).c_str())) {
        MLR_LOGI(kTag, "Foundation write %s: %zu bytes (logged once per path)", host.c_str(), n);
    }
    return ok;
}
// Copies a file, a folder or a link (host paths). false: errno says why.
bool copy_tree_host(const std::string& from, const std::string& to, int depth = 0) {
    struct stat st{};
    if (depth > 128 || ::lstat(from.c_str(), &st) != 0) return false;
    darwin::note_host_path_changed(to);
    if (S_ISLNK(st.st_mode)) {
        char target[4096];
        const ssize_t n = ::readlink(from.c_str(), target, sizeof(target) - 1);
        if (n < 0) return false;
        target[n] = '\0';
        if (::symlink(target, to.c_str()) == 0) return true;
        // A file system without links (an SD card): what it points at.
        return ::stat(from.c_str(), &st) == 0 && copy_tree_host(from, to, depth + 1);
    }
    if (S_ISDIR(st.st_mode)) {
        if (::mkdir(to.c_str(), (st.st_mode & 07777) | 0700) != 0 && errno != EEXIST) return false;
        DIR* d = ::opendir(from.c_str());
        if (!d) return false;
        bool ok = true;
        while (const dirent* e = ::readdir(d)) {
            const std::string n = e->d_name;
            if (n != "." && n != ".." && !copy_tree_host(from + "/" + n, to + "/" + n, depth + 1)) {
                ok = false;
                break;
            }
        }
        const int saved = errno;
        ::closedir(d);
        errno = saved;
        return ok;
    }
    vfs::ensure_file(from);
    const int in = ::open(from.c_str(), O_RDONLY | O_CLOEXEC);
    if (in < 0) return false;
    const int out = ::open(to.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, (st.st_mode & 07777) | 0600);
    if (out < 0) {
        const int saved = errno;
        ::close(in);
        errno = saved;
        return false;
    }
    std::vector<char> buf(1 << 20);
    bool ok = true;
    for (;;) {
        const ssize_t n = ::read(in, buf.data(), buf.size());
        if (n == 0) break;
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        for (ssize_t done = 0; done < n;) {
            const ssize_t w = ::write(out, buf.data() + done, static_cast<size_t>(n - done));
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) {
                ok = false;
                break;
            }
            done += w;
        }
        if (!ok) break;
    }
    const int saved = errno;
    ::close(in);
    if (::close(out) != 0 && ok) ok = false;
    if (!ok) {
        ::unlink(to.c_str());
        errno = saved ? saved : EIO;
    }
    return ok;
}
bool remove_tree_host(const std::string& path) {
    struct stat st{};
    if (::lstat(path.c_str(), &st) != 0) return errno == ENOENT;
    darwin::note_host_path_changed(path);
    if (!S_ISDIR(st.st_mode)) return ::unlink(path.c_str()) == 0;
    if (DIR* d = ::opendir(path.c_str())) {
        while (const dirent* e = ::readdir(d)) {
            const std::string n = e->d_name;
            if (n != "." && n != "..") remove_tree_host(path + "/" + n);
        }
        ::closedir(d);
    }
    return ::rmdir(path.c_str()) == 0;
}
// A rename that also crosses file systems (the update in the temporary folder, the game on the SD card).
bool move_host(const std::string& from, const std::string& to) {
    darwin::note_host_path_changed(from);
    darwin::note_host_path_changed(to);
    if (::rename(from.c_str(), to.c_str()) == 0) return true;
    if (errno != EXDEV) return false;
    if (!copy_tree_host(from, to)) {
        const int saved = errno;
        remove_tree_host(to);
        errno = saved;
        return false;
    }
    return remove_tree_host(from);
}
bool host_exists(const std::string& path) {
    struct stat st{};
    return ::lstat(path.c_str(), &st) == 0;
}
std::string parent_of(std::string p) {
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    const size_t at = p.rfind('/');
    return at == std::string::npos ? std::string(".") : at == 0 ? std::string("/") : p.substr(0, at);
}
std::string join(const std::string& a, const std::string& b) {
    if (a.empty()) return b;
    return a.back() == '/' ? a + b : a + "/" + b;
}
// Every entry below `dir` (host), its path relative to it, folders before what they hold.
void list_tree(const std::string& dir, const std::string& rel, std::vector<std::string>* out, int depth = 0) {
    if (depth > 64) return;
    DIR* d = ::opendir(join(dir, rel).c_str());
    if (!d) return;
    std::vector<std::pair<std::string, bool>> entries;
    while (const dirent* e = ::readdir(d)) {
        const std::string n = e->d_name;
        if (n == "." || n == "..") continue;
        bool folder = e->d_type == DT_DIR;
        if (e->d_type == DT_UNKNOWN) {
            struct stat st{};
            folder = ::lstat(join(join(dir, rel), n).c_str(), &st) == 0 && S_ISDIR(st.st_mode);
        }
        entries.emplace_back(n, folder);
    }
    ::closedir(d);
    std::sort(entries.begin(), entries.end());
    for (const auto& [n, folder] : entries) {
        const std::string r = rel.empty() ? n : rel + "/" + n;
        out->push_back(r);
        if (folder) list_tree(dir, r, out, depth + 1);
    }
}
void* file_attributes(const std::string& host) {
    struct stat st{};
    if (::lstat(host.c_str(), &st) != 0) return nullptr;
    auto* d = static_cast<CFDictObj*>(make_owning_dict(new_dict()));
    const char* type = S_ISDIR(st.st_mode) ? "NSFileTypeDirectory" : S_ISLNK(st.st_mode) ? "NSFileTypeSymbolicLink"
                     : S_ISREG(st.st_mode) ? "NSFileTypeRegular" : "NSFileTypeUnknown";
    const auto put = [&](const char* key, void* v) {
        dict_put(d, key, v);
        release_any(v);
    };
    put("NSFileSize", new_number(st.st_size, static_cast<double>(st.st_size), false));
    dict_put(d, "NSFileType", framework_string_constant(type));
    put("NSFilePosixPermissions", new_number(st.st_mode & 07777, st.st_mode & 07777, false));
    put("NSFileReferenceCount", new_number(st.st_nlink, st.st_nlink, false));
    put("NSFileOwnerAccountID", new_number(501, 501, false));  // the Mac's first user, as the game's own stat says
    put("NSFileGroupOwnerAccountID", new_number(20, 20, false));
    put("NSFileSystemFileNumber", new_number(static_cast<int64_t>(st.st_ino), static_cast<double>(st.st_ino), false));
    const double mtime = static_cast<double>(st.st_mtim.tv_sec) + st.st_mtim.tv_nsec * 1e-9;
    dict_put(d, "NSFileModificationDate", new_date_at_unix(mtime));
    dict_put(d, "NSFileCreationDate", new_date_at_unix(mtime));
    dict_put(d, "NSFileExtensionHidden", g_cf_boolean_false_ptr);
    return objc::autorelease_object(d);
}

// =====================================================================================================================
// NSSet / NSMutableSet: objects by -isEqual: (strings and numbers by value, data by contents, the rest by identity, or by
// the game's own -isEqual: where its class has one)
// =====================================================================================================================
struct SetObj : objc::ObjcObject {
    std::unordered_map<std::string, void*>* items;  // retained
    std::vector<void*>* snapshot;                   // what a for-in loop walks
};
objc::ObjcClass* g_cls_nsset = nullptr;
objc::ObjcClass* g_cls_nsmutableset = nullptr;

void set_dtor(objc::ObjcObject* o) {
    auto* s = static_cast<SetObj*>(o);
    if (s->items) {
        std::vector<void*> gone;
        for (auto& kv : *s->items) gone.push_back(kv.second);
        delete s->items;
        for (void* v : gone) release_any(v);
    }
    delete s->snapshot;
    s->items = nullptr;
    s->snapshot = nullptr;
}
std::unordered_map<std::string, void*>& set_items(SetObj* s) {
    if (!s->items) {
        s->items = new std::unordered_map<std::string, void*>();
        objc::set_object_dtor(s, &set_dtor);
    }
    return *s->items;
}
objc::ObjcClass* set_class(bool editable) { return editable ? g_cls_nsmutableset : g_cls_nsset; }
bool is_set(const void* o) { return o && g_cls_nsset && class_is_kind(objc::object_class(o), g_cls_nsset); }
std::string set_key(const void* o) {
    if (std::string text; cf_value_key(o, &text)) return text;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "\x01%p", o);
    return buf;
}
bool game_equality(const void* o) {
    const objc::ObjcClass* c = o ? objc::object_class(o) : nullptr;
    return c && c->from_game && overrides(o, objc::lookup_class("NSObject"), "isEqual:");
}
// The member equal to `o`; its key in `key`.
void* set_member(SetObj* s, const void* o, std::string* key = nullptr) {
    if (!s || !o) return nullptr;
    auto& items = set_items(s);
    const bool own = objc::raw_class_identity() && set_key(o)[0] == '\x01' && game_equality(o);
    std::string k = own ? own_equality_key(o, [&](const std::string& text) -> const void* {
        const auto it = items.find(text);
        return it != items.end() ? it->second : nullptr;
    }) : set_key(o);
    if (auto it = items.find(k); it != items.end()) {
        if (key) *key = std::move(k);
        return it->second;
    }
    if (own) {
        if (key) *key = std::move(k);
        return nullptr;
    }
    if (game_equality(o)) {
        for (auto& [ik, v] : items) {
            if (fw_msg<bool>(o, "isEqual:", v)) {
                if (key) *key = ik;
                return v;
            }
        }
    }
    return nullptr;
}
void set_add(SetObj* s, void* o) {
    std::string k;  // where it belongs, if it is told by its own -isEqual: (object_key)
    if (!s || !o || set_member(s, o, &k)) return;
    set_items(s).emplace(k.empty() ? set_key(o) : k, retain_any(o));
}
void set_remove(SetObj* s, const void* o) {
    std::string k;
    if (!set_member(s, o, &k)) return;
    auto& items = set_items(s);
    void* v = items[k];
    if (k.starts_with(kOwnEquality)) {
        const std::string last = last_with_hash(k, [&](const std::string& text) { return items.count(text) != 0; });
        items[k] = items[last];
        k = last;
    }
    items.erase(k);
    release_any(v);
}
void set_clear(SetObj* s) {
    std::vector<void*> gone;
    for (auto& kv : set_items(s)) gone.push_back(kv.second);
    set_items(s).clear();
    for (void* v : gone) release_any(v);
}
SetObj* new_set(objc::ObjcClass* cls) {
    auto* s = static_cast<SetObj*>(objc::alloc_object(cls ? cls : g_cls_nsset, sizeof(SetObj)));
    set_items(s);
    return s;
}
// The objects of an array, a set or anything that answers -allObjects.
std::vector<void*> objects_of(const void* c) {
    if (!c) return {};
    if (is_set(c)) return objects_in_set(c);
    if (cf_kind_of(c) == CfKind::kArray) return Readable<CFArrayObj>(c)->items;
    if (fw_responds(c, "allObjects")) {
        void* a = fw_msg(c, "allObjects");
        if (cf_kind_of(a) == CfKind::kArray) return Readable<CFArrayObj>(a)->items;
    }
    return {};
}
std::vector<void*> objects_in_set(const void* set) {
    const Readable<SetObj> s(set);
    std::vector<void*> out;
    for (auto& kv : set_items(s)) out.push_back(kv.second);
    return out;
}
// The member of `set`, an NSSet of any kind, equal to `o`.
void* member_of(const void* set, const void* o) {
    if (is_foreign_storage<SetObj>(set)) return o ? ask(set, MLR_SEL("member:"), o) : nullptr;
    return set_member(static_cast<SetObj*>(const_cast<void*>(set)), o);
}
void* set_of_objects(const std::vector<void*>& objects, bool editable) {
    SetObj* s = new_set(set_class(editable));
    for (void* o : objects) set_add(s, o);
    return s;
}
void* set_with(objc::ObjcClass* cls, const std::vector<void*>& objects) {
    SetObj* s = new_set(cls);
    for (void* o : objects) set_add(s, o);
    return objc::autorelease_made(s);
}

// =====================================================================================================================
// Enumerators that hold what they walk: {arr, idx} as the core's NSEnumerator, the array retained
// =====================================================================================================================
struct OwningEnumObj : objc::ObjcObject {
    CFArrayObj* arr;
    size_t idx;
    std::string* base;  // a directory enumerator's folder (host path), for -fileAttributes
    uint64_t above;     // '/' in front of the folder's own entries (file URLs: the folder's path), for -level
};
objc::ObjcClass* g_cls_owning_enum = nullptr;
objc::ObjcClass* g_cls_dir_enum = nullptr;
void owning_enum_dtor(objc::ObjcObject* o) {
    auto* e = static_cast<OwningEnumObj*>(o);
    release_any(e->arr);
    delete e->base;
}
// `arr` (+1) is taken over.
void* new_enumerator(CFArrayObj* arr, objc::ObjcClass* cls = nullptr, std::string base = {}) {
    auto* e = static_cast<OwningEnumObj*>(objc::alloc_object(cls ? cls : g_cls_owning_enum, sizeof(OwningEnumObj)));
    e->arr = arr;
    e->idx = 0;
    e->above = 0;
    e->base = base.empty() ? nullptr : new std::string(std::move(base));
    objc::set_object_dtor(e, &owning_enum_dtor);
    return objc::autorelease_object(e);
}

// for-in over a dictionary walks its keys, a caller's buffer at a time; the dictionary has the key objects (DictStore).
// Until 0.5.82 the next loop over it freed the keys of the one before: a loop inside a loop over the same dictionary, or
// two threads, read freed strings.
size_t dict_fast_enum(CFDictObj* d, objc::SEL, FastEnumState* st, void** objects, size_t room) {
    if (!d || !st || !objects) return 0;
    if (st->state == 0) st->extra[0] = st->extra[1] = st->extra[2] = 0;
    const size_t n = d->kv.walk(st->extra, objects, room, +[](const DictStore& kv, const std::string& k, bool* made) -> void* {
        void* plain = nullptr;
        if (cf_plain_key_value(k, &plain)) return plain;
        *made = !cf_key_needs_object(k);
        return key_object(kv, k);
    });
    st->state = 1;
    st->items = objects;
    st->mutations = &g_no_mutations;
    return n;
}

// =====================================================================================================================
// Performs, timers and threads with a block
// =====================================================================================================================
// What a timer, a thread or a delayed perform calls: a block (copied), or a selector of a target with an argument.
struct CallTargetObj : objc::ObjcObject {
    void* block;     // copied
    void* target;    // retained
    void* argument;  // retained
    objc::SEL selector;
    std::atomic<bool> cancelled;
};
objc::ObjcClass* g_cls_call_target = nullptr;
std::mutex g_pending_mtx;
std::vector<CallTargetObj*> g_pending_performs;  // delayed performs not run yet, not retained (dtor removes them)
void call_target_dtor(objc::ObjcObject* o) {
    auto* c = static_cast<CallTargetObj*>(o);
    if (c->block) darwin_Block_release(c->block);
    release_any(c->target);
    release_any(c->argument);
    std::lock_guard lock(g_pending_mtx);
    g_pending_performs.erase(std::remove(g_pending_performs.begin(), g_pending_performs.end(), c), g_pending_performs.end());
}
CallTargetObj* new_call_target(void* block, void* target, objc::SEL sel, void* arg) {
    auto* c = static_cast<CallTargetObj*>(objc::alloc_object(g_cls_call_target, sizeof(CallTargetObj)));
    c->block = block ? darwin_Block_copy(block) : nullptr;
    c->target = retain_any(target);
    c->argument = retain_any(arg);
    c->selector = sel;
    objc::set_object_dtor(c, &call_target_dtor);
    return c;  // +1
}
void perform_on_main(void* target, objc::SEL sel, void* arg, bool wait) {
    if (!target || !sel) return;
    if (wait && fw_msg<bool>(objc::lookup_class("NSThread"), "isMainThread")) {
        objc::mlr_objc_msgSend(target, sel, arg);
        return;
    }
    retain_any(target);
    retain_any(arg);
    if (!wait) {
        on_main_run_loop([target, sel, arg] {
            objc::mlr_objc_msgSend(target, sel, arg);
            release_any(target);
            release_any(arg);
        });
        return;
    }
    auto done = std::make_shared<std::pair<std::mutex, std::condition_variable>>();
    auto finished = std::make_shared<bool>(false);
    on_main_run_loop([target, sel, arg, done, finished] {
        objc::mlr_objc_msgSend(target, sel, arg);
        release_any(target);
        release_any(arg);
        std::lock_guard lock(done->first);
        *finished = true;
        done->second.notify_all();
    });
    std::unique_lock lock(done->first);
    done->second.wait(lock, [&] { return *finished; });
}

// =====================================================================================================================
// NSInputStream
// =====================================================================================================================
struct InputStreamObj : objc::ObjcObject {
    std::string path;            // a file's host path; "" for data
    std::vector<uint8_t> data;   // what -initWithData: gave
    size_t pos = 0;
    int fd = -1;
    int64_t status = 0;          // NSStreamStatus: 0 not open, 2 open, 5 at end, 6 closed, 7 error
    int error = 0;
    void* delegate = nullptr;    // not retained
    ~InputStreamObj() {
        if (fd >= 0) ::close(fd);
    }
};
objc::ObjcClass* g_cls_input_stream = nullptr;

// =====================================================================================================================
// NSURLSession: requests on threads of their own (perform_host_request, as NSURLConnection), the handler on that thread
// =====================================================================================================================
struct UrlTaskObj;
// An invalidated session keeps its delegate until its last task has finished and reported to it, then tells the
// delegate (URLSession:didBecomeInvalidWithError:) and lets it go, as Foundation does. Until 2026-12-21 both
// -finishTasksAndInvalidate and -invalidateAndCancel let the delegate go at once, so a task still on its way finished
// without any callback (the usual "start the task, then finishTasksAndInvalidate" of code without a completion
// handler), and -invalidateAndCancel cancelled nothing.
struct UrlSessionObj : objc::ObjcObject {
    void* configuration = nullptr;   // retained
    void* delegate = nullptr;        // retained until the session has become invalid (see above)
    std::mutex mtx;                  // tasks, invalidated, and the delegate once invalidated
    std::vector<UrlTaskObj*> tasks;  // made and not finished yet, retained (the session holds its tasks until then)
    bool invalidated = false;
    bool shared = false;             // +sharedSession: cannot be invalidated
    ~UrlSessionObj();
};
struct UrlTaskObj : objc::ObjcObject {
    void* session = nullptr;   // retained
    void* request = nullptr;   // retained
    void* delegate = nullptr;  // retained (NSURLSessionTask.delegate, macOS 12+)
    void* handler = nullptr;   // a copy
    void* response = nullptr;  // retained, once there
    void* error = nullptr;     // retained, once there
    bool download = false;
    std::atomic<int64_t> state{1};  // NSURLSessionTaskState: 0 running, 1 suspended, 2 canceling, 3 completed
    std::atomic<int64_t> received{0}, expected{-1};
    uint64_t id = 0;
    ~UrlTaskObj() {
        for (void* o : {session, request, delegate, response, error}) release_any(o);
        if (handler) darwin_Block_release(handler);
    }
};
UrlSessionObj::~UrlSessionObj() {
    release_any(configuration);
    release_any(delegate);
}
objc::ObjcClass* g_cls_url_session = nullptr;
objc::ObjcClass* g_cls_url_task = nullptr;
objc::ObjcClass* g_cls_url_download_task = nullptr;

// The invalidated session has no task left: its delegate hears of it once and is let go.
void url_session_became_invalid(UrlSessionObj* s) {
    void* delegate = nullptr;
    {
        std::lock_guard lock(s->mtx);
        delegate = std::exchange(s->delegate, nullptr);
    }
    if (!delegate) return;
    if (fw_responds(delegate, "URLSession:didBecomeInvalidWithError:")) {
        objc::AutoreleasePoolScope pool;
        fw_msg<void>(delegate, "URLSession:didBecomeInvalidWithError:", static_cast<void*>(s), static_cast<void*>(nullptr));
    }
    release_any(delegate);
}
// A task has finished (its callbacks are done): the session lets it go, and an invalidated one that was waiting for
// its last task becomes invalid now.
void url_task_finished(UrlTaskObj* t) {
    auto* s = static_cast<UrlSessionObj*>(t->session);
    if (!s) return;
    bool listed = false, last = false;
    {
        std::lock_guard lock(s->mtx);
        const auto it = std::find(s->tasks.begin(), s->tasks.end(), t);
        if (it != s->tasks.end()) {
            s->tasks.erase(it);
            listed = true;
        }
        last = s->invalidated && s->tasks.empty();
    }
    if (last) url_session_became_invalid(s);
    if (listed) objc::release_object(t);  // the session's reference; `t` keeps the session, so `s` was alive above
}

void run_url_task(UrlTaskObj* t) {
    objc::AutoreleasePoolScope outer;
    const HostHttpRequest req = snapshot_request(t->request);
    HostHttpResponse resp;
    if (t->state.load() != 2) perform_host_request(req, resp);  // cancelled before it started: no request is made
    if (t->state.load() == 2) {
        resp = HostHttpResponse{};
        resp.error = -999;  // NSURLErrorCancelled
        resp.message = "cancelled";
    }
    void* response = resp.error == 0 ? make_http_response(resp, req.url) : nullptr;
    void* error = resp.error == 0 ? nullptr : make_url_error(resp.error, resp.message, req.url);
    t->response = response;
    t->error = error;
    t->received.store(static_cast<int64_t>(resp.body.size()));
    t->expected.store(static_cast<int64_t>(resp.body.size()));
    auto* session = static_cast<UrlSessionObj*>(t->session);
    // Held for the callbacks below. The session keeps its delegate while this task is in its list; a task made after
    // the session was invalidated is not, so the pointer is read and retained under the session's lock.
    void* delegate = retain_any(t->delegate);
    if (!delegate && session) {
        std::lock_guard lock(session->mtx);
        delegate = retain_any(session->delegate);
    }
    if (t->handler) {
        objc::AutoreleasePoolScope pool;
        if (t->download) {
            std::string file;
            if (!error) {
                file = std::string(cf_string_utf8(foundation_temp_dir())) + "CFNetworkDownload_" + std::to_string(t->id) + ".tmp";
                const std::string host = darwin::remap_darwin_path(file.c_str());
                make_dirs(parent_of(file), true);
                if (!write_file_whole(host, std::string(resp.body.begin(), resp.body.end()))) file.clear();
            }
            void* location = file.empty() ? nullptr : nsurl_fileURLWithPath(g_cls_nsurl, nullptr, make_nsstring(file));
            invoke_block(t->handler, location, response, error);
            if (!file.empty()) ::unlink(darwin::remap_darwin_path(file.c_str()).c_str());
        } else {
            void* data = error ? nullptr : objc::autorelease_object(new_data(resp.body.data(), resp.body.size()));
            invoke_block(t->handler, data, response, error);
        }
    } else if (delegate) {
        objc::AutoreleasePoolScope pool;
        bool allowed = true;
        if (!error && !t->download && fw_responds(delegate, "URLSession:dataTask:didReceiveResponse:completionHandler:")) {
            struct RespState {
                std::mutex m;
                std::condition_variable cv;
                bool done = false;
                int64_t disposition = 1;  // NSURLSessionResponseAllow
            };
            struct RespBlock {
                void* isa;
                int32_t flags;
                int32_t reserved;
                void (*invoke)(RespBlock*, int64_t);
                void* descriptor;
                std::shared_ptr<RespState> state;
                std::atomic<int> refs{2};
            };
            struct RespDesc {
                unsigned long reserved;
                unsigned long size;
            };
            static RespDesc s_desc{0, sizeof(RespBlock)};
            auto st = std::make_shared<RespState>();
            auto* rb = new RespBlock{
                objc::lookup_class("__NSGlobalBlock__"),
                1 << 28,  // BLOCK_IS_GLOBAL: Block_copy returns self
                0,
                +[](RespBlock* b, int64_t disp) {
                    if (!b) return;
                    if (auto state = b->state) {
                        std::lock_guard lk(state->m);
                        if (!state->done) {
                            state->disposition = disp;
                            state->done = true;
                            state->cv.notify_all();
                        }
                    }
                    if (b->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete b;
                },
                &s_desc,
                st,
            };
            fw_msg<void>(delegate, "URLSession:dataTask:didReceiveResponse:completionHandler:", session,
                         static_cast<void*>(t), response, static_cast<void*>(rb));
            {
                std::unique_lock lk(st->m);
                st->cv.wait_for(lk, std::chrono::seconds(10), [&] { return st->done; });
                allowed = (st->disposition != 0);
            }
            if (rb->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete rb;
        }
        if (allowed && !error && fw_responds(delegate, "URLSession:dataTask:didReceiveData:") && !resp.body.empty()) {
            fw_msg<void>(delegate, "URLSession:dataTask:didReceiveData:", session, static_cast<void*>(t),
                         objc::autorelease_object(new_data(resp.body.data(), resp.body.size())));
        }
        if (fw_responds(delegate, "URLSession:task:didCompleteWithError:")) {
            fw_msg<void>(delegate, "URLSession:task:didCompleteWithError:", session, static_cast<void*>(t), error);
        }
    }
    release_any(delegate);
    t->state.store(3);
    url_task_finished(t);
    objc::release_object(t);  // the running task's reference
}
// The task runs on a thread of its own, which holds a reference to it.
void start_url_task(UrlTaskObj* t) {
    objc::retain_object(t);
    std::thread([t] {
        pthread_setname_np(pthread_self(), "mlr-urlsession");
        run_url_task(t);
    }).detach();
}
void* new_url_task(UrlSessionObj* session, void* request, void* handler, bool download) {
    static std::atomic<uint64_t> s_ids{1};
    auto* t = objc::make_object<UrlTaskObj>(download ? g_cls_url_download_task : g_cls_url_task);
    t->session = retain_any(session);
    t->request = retain_any(request);
    t->handler = handler ? darwin_Block_copy(handler) : nullptr;
    t->download = download;
    t->id = s_ids.fetch_add(1);
    if (session) {
        // A session that is invalid already has no delegate left and waits for nothing: its tasks are on their own.
        std::lock_guard lock(session->mtx);
        if (!session->invalidated) {
            objc::retain_object(t);
            session->tasks.push_back(t);
        }
    }
    return objc::autorelease_object(t);
}
// -finishTasksAndInvalidate (cancel = false) and -invalidateAndCancel: no effect on the shared session (Foundation).
void invalidate_url_session(UrlSessionObj* s, bool cancel) {
    if (!s || s->shared) return;
    std::vector<UrlTaskObj*> unstarted;  // never resumed and cancelled now: each reports that on a thread of its own
    bool idle = false;
    {
        std::lock_guard lock(s->mtx);
        s->invalidated = true;
        if (cancel) {
            for (UrlTaskObj* t : s->tasks) {
                if (url_task_cancel_state(t->state) == UrlTaskCancel::kUnstarted) unstarted.push_back(t);
            }
        }
        idle = s->tasks.empty();
    }
    // The tasks are in the session's list (retained) until they finish, and they finish only on the threads started
    // here: every pointer is alive.
    for (UrlTaskObj* t : unstarted) start_url_task(t);
    if (!idle) return;  // the last task to finish makes the session invalid (url_task_finished)
    // Not inside the game's call: Foundation tells the delegate later, on the delegate queue.
    objc::retain_object(s);
    std::thread([s] {
        pthread_setname_np(pthread_self(), "mlr-urlsession");
        url_session_became_invalid(s);
        objc::release_object(s);
    }).detach();
}
// An NSURL as a request.
void* request_for(void* url) {
    objc::ObjcClass* rq = objc::lookup_class("NSMutableURLRequest");
    return rq && url ? fw_msg(rq, "requestWithURL:", url) : nullptr;
}

}  // namespace

extern "C" void* mlr_fw_set_with_objects_impl(void* cls, objc::SEL, void* first, const uint64_t* va) {
    std::vector<void*> objects;
    if (first) {
        objects.push_back(first);
        for (size_t i = 0; i < 4096 && va[i]; ++i) objects.push_back(reinterpret_cast<void*>(va[i]));
    }
    return set_with(static_cast<objc::ObjcClass*>(cls), objects);
}

void* cf_key_object(const DictStore& kv, const std::string& k, bool* made) {
    void* key = key_object(kv, k);
    if (made) *made = key_is_made(key);
    return key;
}
bool cf_is_ns_set(const void* obj) { return is_set(obj); }
std::vector<void*> cf_ns_set_objects(const void* set) { return is_set(set) ? objects_of(set) : std::vector<void*>(); }
void* cf_ns_set_member(const void* set, const void* value) {
    return is_set(set) ? member_of(set, value) : nullptr;
}
void cf_ns_set_change(void* set, void* value, CfSetChange what) {
    if (!is_set(set)) return;
    if (is_foreign_storage<SetObj>(set)) {
        switch (what) {
            case CfSetChange::kAdd: return ask<void>(set, MLR_SEL("addObject:"), value);
            case CfSetChange::kRemove: return ask<void>(set, MLR_SEL("removeObject:"), value);
            case CfSetChange::kClear: return ask<void>(set, MLR_SEL("removeAllObjects"));
        }
    }
    auto* s = static_cast<SetObj*>(set);
    switch (what) {
        case CfSetChange::kAdd: set_add(s, value); break;
        case CfSetChange::kRemove: set_remove(s, value); break;
        case CfSetChange::kClear: set_clear(s); break;
    }
}

namespace {

#include "frameworks_pointer_tables.inl"
#include "frameworks_small_classes.inl"
#include "frameworks_ordered_set.inl"

// "*" is any text, "?" any one letter (-[NSString isCaseInsensitiveLike:]).
bool like16(const std::u16string& text, const std::u16string& pattern) {
    size_t t = 0, p = 0, star = std::u16string::npos, from = 0;
    while (t < text.size()) {
        if (p < pattern.size() && (pattern[p] == u'?' || (pattern[p] != u'*' && compare16(text.substr(t, 1), pattern.substr(p, 1), kCaseInsensitive) == 0))) {
            ++t, ++p;
        } else if (p < pattern.size() && pattern[p] == u'*') {
            star = p++;
            from = t;
        } else if (star != std::u16string::npos) {
            p = star + 1;
            t = ++from;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == u'*') ++p;
    return p == pattern.size();
}

#define M(cls, sel, ...) objc::register_method(cls, sel, ::machlator::x86::host_fn(__VA_ARGS__))
#define CM(cls, sel, ...) objc::register_class_method(cls, sel, ::machlator::x86::host_fn(__VA_ARGS__))
#define ACM(cls, sel, ...) add_class_method(cls, sel, ::machlator::x86::host_fn(__VA_ARGS__))
#include "frameworks_invocation.inl"
#undef M
#undef CM
#undef ACM

void register_foundation_more(loader::SymbolResolver& resolver) {
    using objc::IMP;
    using objc::ObjcClass;
    using objc::ObjcObject;
    using objc::SEL;
    ObjcClass* nsobj = objc::lookup_class("NSObject");
    auto cls_or_new = [&](const char* name, ObjcClass* super, size_t size = sizeof(ObjcObject)) {
        ObjcClass* c = objc::register_class(name, super, size);
        resolver.register_host_symbol(std::string("_OBJC_CLASS_$_") + name, c);
        resolver.register_host_symbol(std::string("_OBJC_METACLASS_$_") + name, c->isa);
        return c;
    };
#define M(cls, sel, ...) objc::register_method(cls, sel, ::machlator::x86::host_fn(__VA_ARGS__))
#define CM(cls, sel, ...) objc::register_class_method(cls, sel, ::machlator::x86::host_fn(__VA_ARGS__))
#define AM(cls, sel, ...) add_method(cls, sel, ::machlator::x86::host_fn(__VA_ARGS__))
#define ACM(cls, sel, ...) add_class_method(cls, sel, ::machlator::x86::host_fn(__VA_ARGS__))

    resolver.register_host_symbol("_NSStringFromClass", ::machlator::x86::host_fn(+[](ObjcClass* c) -> void* {
        return c ? new_text(c->name ? c->name : "") : nullptr;
    }));

    // --- NSObject ------------------------------------------------------------------------------------------------
    AM(nsobj, "performSelector:withObject:withObject:", +[](ObjcObject* self, SEL, SEL sel, void* a, void* b) -> void* {
        return self && sel ? reinterpret_cast<void* (*)(void*, SEL, void*, void*)>(objc::mlr_objc_msgSend)(self, sel, a, b) : nullptr;
    });
    AM(nsobj, "isProxy", +[](ObjcObject*, SEL) -> bool { return false; });
    AM(nsobj, "superclass", +[](ObjcObject* self, SEL) -> void* {
        const ObjcClass* c = self ? objc::object_class(self) : nullptr;
        return c ? c->superclass : nullptr;
    });
    ACM(nsobj, "superclass", +[](ObjcClass* self, SEL) -> void* { return self ? self->superclass : nullptr; });
    ACM(nsobj, "isSubclassOfClass:", +[](ObjcClass* self, SEL, ObjcClass* other) -> bool { return class_is_kind(self, other); });
    ACM(nsobj, "instancesRespondToSelector:", +[](ObjcClass* self, SEL, SEL sel) -> bool {
        if (!self || !sel) return false;
        // Answered the way -respondsToSelector: is for an instance: by the methods of the class chain.
        return chain_has(self, sel);
    });
    ACM(nsobj, "className", +[](ObjcClass* self, SEL) -> void* { return new_text(self && self->name ? self->name : ""); });
    AM(nsobj, "className", +[](ObjcObject* self, SEL) -> void* { return new_text(objc_class_name(self)); });
    AM(nsobj, "methodForSelector:", +[](ObjcObject* self, SEL, SEL sel) -> void* {
        return self ? find_imp(objc::object_class(self), sel) : nullptr;
    });
    ACM(nsobj, "methodForSelector:", +[](ObjcClass* self, SEL, SEL sel) -> void* { return self ? find_imp(self->isa, sel) : nullptr; });
    ACM(nsobj, "instanceMethodForSelector:", +[](ObjcClass* self, SEL, SEL sel) -> void* { return find_imp(self, sel); });
    // Delayed performs run from the main run loop (a timer of their own); main-thread performs are its sources.
    g_cls_call_target = cls_or_new("MLRCallTarget", nsobj, sizeof(CallTargetObj));
    M(g_cls_call_target, "mlrFire:", +[](CallTargetObj* c, SEL, void* timer) {
        if (!c || c->cancelled.load()) return;
        {
            std::lock_guard lock(g_pending_mtx);
            g_pending_performs.erase(std::remove(g_pending_performs.begin(), g_pending_performs.end(), c), g_pending_performs.end());
        }
        if (c->block) invoke_block(c->block, timer);
        else if (c->target && c->selector) objc::mlr_objc_msgSend(c->target, c->selector, c->argument);
    });
    M(g_cls_call_target, "mlrTick:", +[](CallTargetObj* c, SEL, void* timer) {
        if (c && c->block) invoke_block(c->block, timer);
    });
    M(g_cls_call_target, "mlrRun:", +[](CallTargetObj* c, SEL, void*) {
        if (c && c->block) invoke_block(c->block);
    });
    static void (*const perform_later)(void*, SEL, void*, double) = +[](void* target, SEL sel, void* arg, double delay) {
        if (!target || !sel) return;
        CallTargetObj* c = new_call_target(nullptr, target, sel, arg);
        {
            std::lock_guard lock(g_pending_mtx);
            g_pending_performs.push_back(c);
        }
        fw_msg(objc::lookup_class("NSTimer"), "scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:", std::max(0.0, delay),
               static_cast<void*>(c), objc::register_selector("mlrFire:"), static_cast<void*>(nullptr), false);
        objc::release_object(c);  // the timer holds it
    };
    AM(nsobj, "performSelector:withObject:afterDelay:", +[](ObjcObject* self, SEL, SEL sel, void* arg, double delay) {
        perform_later(self, sel, arg, delay);
    });
    AM(nsobj, "performSelector:withObject:afterDelay:inModes:", +[](ObjcObject* self, SEL, SEL sel, void* arg, double delay, void*) {
        perform_later(self, sel, arg, delay);
    });
    static void (*const cancel_performs)(void*, SEL, void*, bool) = +[](void* target, SEL sel, void* arg, bool any) {
        std::lock_guard lock(g_pending_mtx);
        for (CallTargetObj* c : g_pending_performs) {
            if (c->target != target) continue;
            if (!any && (c->selector != sel || !(c->argument == arg || objects_equal(c->argument, arg)))) continue;
            c->cancelled.store(true);
        }
    };
    ACM(nsobj, "cancelPreviousPerformRequestsWithTarget:", +[](ObjcClass*, SEL, void* target) { cancel_performs(target, nullptr, nullptr, true); });
    ACM(nsobj, "cancelPreviousPerformRequestsWithTarget:selector:object:", +[](ObjcClass*, SEL, void* target, SEL sel, void* arg) {
        cancel_performs(target, sel, arg, false);
    });
    AM(nsobj, "performSelectorOnMainThread:withObject:waitUntilDone:", +[](ObjcObject* self, SEL, SEL sel, void* arg, bool wait) {
        perform_on_main(self, sel, arg, wait);
    });
    AM(nsobj, "performSelectorOnMainThread:withObject:waitUntilDone:modes:", +[](ObjcObject* self, SEL, SEL sel, void* arg, bool wait, void*) {
        perform_on_main(self, sel, arg, wait);
    });
    // Another thread than the main one: run where the call is (its run loop is not served here).
    AM(nsobj, "performSelector:onThread:withObject:waitUntilDone:", +[](ObjcObject* self, SEL, SEL sel, void* thread, void* arg, bool wait) {
        if (thread && thread == fw_msg(objc::lookup_class("NSThread"), "mainThread")) perform_on_main(self, sel, arg, wait);
        else if (self && sel) objc::mlr_objc_msgSend(self, sel, arg);
    });
    AM(nsobj, "performSelectorInBackground:withObject:", +[](ObjcObject* self, SEL, SEL sel, void* arg) {
        if (!self || !sel) return;
        fw_msg<void>(objc::lookup_class("NSThread"), "detachNewThreadSelector:toTarget:withObject:", sel, static_cast<void*>(self), arg);
    });

    // --- NSTimer and NSThread with a block -----------------------------------------------------------------------
    if (ObjcClass* timer = objc::lookup_class("NSTimer")) {
        static void* (*const block_timer)(ObjcClass*, double, bool, void*, bool) = +[](ObjcClass* c, double ti, bool repeats, void* blk, bool scheduled) -> void* {
            CallTargetObj* target = new_call_target(blk, nullptr, nullptr, nullptr);
            void* t = fw_msg(c, scheduled ? "scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:"
                                          : "timerWithTimeInterval:target:selector:userInfo:repeats:",
                             ti, static_cast<void*>(target), objc::register_selector("mlrTick:"), static_cast<void*>(nullptr), repeats);
            objc::release_object(target);
            return t;
        };
        ACM(timer, "scheduledTimerWithTimeInterval:repeats:block:", +[](ObjcClass* c, SEL, double ti, bool repeats, void* blk) -> void* {
            return block_timer(c, ti, repeats, blk, true);
        });
        ACM(timer, "timerWithTimeInterval:repeats:block:", +[](ObjcClass* c, SEL, double ti, bool repeats, void* blk) -> void* {
            return block_timer(c, ti, repeats, blk, false);
        });
        AM(timer, "setTolerance:", +[](ObjcObject*, SEL, double) {});
        AM(timer, "tolerance", +[](ObjcObject*, SEL) -> double { return 0.0; });
    }
    if (ObjcClass* thread = objc::lookup_class("NSThread")) {
        AM(thread, "initWithBlock:", +[](ObjcObject* self, SEL, void* blk) -> void* {
            CallTargetObj* target = new_call_target(blk, nullptr, nullptr, nullptr);
            void* t = fw_msg(self, "initWithTarget:selector:object:", static_cast<void*>(target), objc::register_selector("mlrRun:"),
                             static_cast<void*>(nullptr));
            objc::release_object(target);
            return t;
        });
        ACM(thread, "detachNewThreadWithBlock:", +[](ObjcClass* c, SEL, void* blk) {
            CallTargetObj* target = new_call_target(blk, nullptr, nullptr, nullptr);
            fw_msg<void>(c, "detachNewThreadSelector:toTarget:withObject:", objc::register_selector("mlrRun:"), static_cast<void*>(target),
                         static_cast<void*>(nullptr));
            objc::release_object(target);
        });
        AM(thread, "setQualityOfService:", +[](ObjcObject*, SEL, int64_t) {});
        AM(thread, "qualityOfService", +[](ObjcObject*, SEL) -> int64_t { return -1; });
        AM(thread, "setThreadPriority:", +[](ObjcObject*, SEL, double) {});
    }

    // --- NSProcessInfo: the program's own arguments (a program started again with some, an updater) -------------------
    if (g_cls_nsprocessinfo) {
        M(g_cls_nsprocessinfo, "arguments", +[](void*, SEL) -> void* {
            auto* r = new_owning_array();
            const auto add = [&](const std::string& s) {
                void* t = make_nsstring(s);
                arr_insert(r, r->items.size(), t);
                release_any(t);
            };
            add(g_bundle_dir + "/Contents/MacOS/" + g_executable_name);
            char** argv = *darwin_NSGetArgv();
            for (int i = 1; argv && argv[0] && argv[i] && i < 4096; ++i) add(argv[i]);
            return objc::autorelease_object(r);
        });
    }

    // --- NSNumber ------------------------------------------------------------------------------------------------
    {
        ObjcClass* n = g_cls_nsnumber;
        ACM(n, "numberWithUnsignedChar:", +[](ObjcClass*, SEL, uint8_t v) -> void* { return objc::autorelease_object(new_number(v, v, false)); });
        ACM(n, "numberWithUnsignedShort:", +[](ObjcClass*, SEL, uint16_t v) -> void* { return objc::autorelease_object(new_number(v, v, false)); });
        ACM(n, "numberWithUnsignedInt:", +[](ObjcClass*, SEL, uint32_t v) -> void* { return objc::autorelease_object(new_number(v, v, false)); });
        ACM(n, "numberWithInt:", +[](ObjcClass*, SEL, int32_t v) -> void* { return objc::autorelease_object(new_number(v, v, false)); });
        ACM(n, "numberWithInteger:", +[](ObjcClass*, SEL, int64_t v) -> void* { return objc::autorelease_object(new_number(v, static_cast<double>(v), false)); });
        AM(n, "initWithUnsignedChar:", +[](ObjcObject* self, SEL, uint8_t v) -> void* { return fw_msg(self, "initWithLongLong:", static_cast<int64_t>(v)); });
        AM(n, "initWithUnsignedShort:", +[](ObjcObject* self, SEL, uint16_t v) -> void* { return fw_msg(self, "initWithLongLong:", static_cast<int64_t>(v)); });
        AM(n, "charValue", +[](ObjcObject* self, SEL) -> int8_t { return static_cast<int8_t>(number_as_int(self)); });
        AM(n, "unsignedCharValue", +[](ObjcObject* self, SEL) -> uint8_t { return static_cast<uint8_t>(number_as_int(self)); });
        AM(n, "shortValue", +[](ObjcObject* self, SEL) -> int16_t { return static_cast<int16_t>(number_as_int(self)); });
        AM(n, "unsignedShortValue", +[](ObjcObject* self, SEL) -> uint16_t { return static_cast<uint16_t>(number_as_int(self)); });
        AM(n, "intValue", +[](ObjcObject* self, SEL) -> int32_t { return static_cast<int32_t>(number_as_int(self)); });
        AM(n, "unsignedIntValue", +[](ObjcObject* self, SEL) -> uint32_t { return static_cast<uint32_t>(number_as_int(self)); });
        AM(n, "integerValue", +[](ObjcObject* self, SEL) -> int64_t { return number_as_int(self); });
        AM(n, "unsignedIntegerValue", +[](ObjcObject* self, SEL) -> uint64_t { return static_cast<uint64_t>(number_as_int(self)); });
        AM(n, "floatValue", +[](ObjcObject* self, SEL) -> float { return static_cast<float>(number_as_double(self)); });
        AM(n, "doubleValue", +[](ObjcObject* self, SEL) -> double { return number_as_double(self); });
        AM(n, "boolValue", +[](ObjcObject* self, SEL) -> bool { return number_as_double(self) != 0.0; });
    }

    // --- NSCharacterSet ------------------------------------------------------------------------------------------
    if (ObjcClass* cs = objc::lookup_class("NSCharacterSet")) {
        static ObjcObject* (*const make_set)(ObjcClass*, bool (*)(unsigned), bool) = +[](ObjcClass* c, bool (*in)(unsigned), bool non_ascii) -> ObjcObject* {
            auto* s = static_cast<CharSetObj*>(make_char_set(c, false, ""));
            for (unsigned ch = 0; ch < 128; ++ch) {
                if (in(ch)) s->bits[ch >> 6] |= uint64_t{1} << (ch & 63);
            }
            s->non_ascii = non_ascii;
            return s;
        };
        // The sets of all scripts count every character above ASCII in (letters, alphanumerics) or out (the rest).
        ACM(cs, "newlineCharacterSet", +[](ObjcClass* c, SEL) -> void* {
            static ObjcObject* const s = make_set(c, +[](unsigned ch) { return ch == '\n' || ch == '\r' || ch == '\v' || ch == '\f'; }, false);
            return s;
        });
        ACM(cs, "decimalDigitCharacterSet", +[](ObjcClass* c, SEL) -> void* {
            static ObjcObject* const s = make_set(c, +[](unsigned ch) { return ch >= '0' && ch <= '9'; }, false);
            return s;
        });
        ACM(cs, "letterCharacterSet", +[](ObjcClass* c, SEL) -> void* {
            static ObjcObject* const s = make_set(c, +[](unsigned ch) { return std::isalpha(static_cast<int>(ch)) != 0; }, true);
            return s;
        });
        ACM(cs, "alphanumericCharacterSet", +[](ObjcClass* c, SEL) -> void* {
            static ObjcObject* const s = make_set(c, +[](unsigned ch) { return std::isalnum(static_cast<int>(ch)) != 0; }, true);
            return s;
        });
        ACM(cs, "uppercaseLetterCharacterSet", +[](ObjcClass* c, SEL) -> void* {
            static ObjcObject* const s = make_set(c, +[](unsigned ch) { return ch >= 'A' && ch <= 'Z'; }, false);
            return s;
        });
        ACM(cs, "lowercaseLetterCharacterSet", +[](ObjcClass* c, SEL) -> void* {
            static ObjcObject* const s = make_set(c, +[](unsigned ch) { return ch >= 'a' && ch <= 'z'; }, false);
            return s;
        });
        ACM(cs, "punctuationCharacterSet", +[](ObjcClass* c, SEL) -> void* {
            static ObjcObject* const s = make_set(c, +[](unsigned ch) { return ch < 128 && std::strchr("!\"#%&'()*,-./:;?@[\\]_{}", static_cast<int>(ch)) && ch; }, false);
            return s;
        });
        ACM(cs, "symbolCharacterSet", +[](ObjcClass* c, SEL) -> void* {
            static ObjcObject* const s = make_set(c, +[](unsigned ch) { return ch < 128 && std::strchr("$+<=>^`|~", static_cast<int>(ch)) && ch; }, false);
            return s;
        });
        ACM(cs, "controlCharacterSet", +[](ObjcClass* c, SEL) -> void* {
            static ObjcObject* const s = make_set(c, +[](unsigned ch) { return ch < 32 || ch == 127; }, false);
            return s;
        });
        ACM(cs, "characterSetWithCharactersInString:", +[](ObjcClass* c, SEL, void* str) -> void* {
            auto* s = static_cast<CharSetObj*>(make_char_set(c, false, ""));
            for (const char16_t ch : cf_string_utf16(str)) {
                if (ch < 128) s->bits[ch >> 6] |= uint64_t{1} << (ch & 63);
                else s->non_ascii = true;  // the set holds characters above ASCII: here, all of them
            }
            return objc::autorelease_object(s);
        });
        ACM(cs, "characterSetWithRange:", +[](ObjcClass* c, SEL, uint64_t loc, uint64_t len) -> void* {
            auto* s = static_cast<CharSetObj*>(make_char_set(c, false, ""));
            for (uint64_t ch = loc; ch < loc + len && ch < 128; ++ch) s->bits[ch >> 6] |= uint64_t{1} << (ch & 63);
            s->non_ascii = loc + len > 128;
            return objc::autorelease_object(s);
        });
        AM(cs, "invertedSet", +[](ObjcObject* self, SEL) -> void* {
            const CharSetObj* from = char_set_of(self);
            auto* s = static_cast<CharSetObj*>(make_char_set(const_cast<ObjcClass*>(objc::object_class(self)), false, ""));
            s->bits[0] = from ? ~from->bits[0] : ~uint64_t{0};
            s->bits[1] = from ? ~from->bits[1] : ~uint64_t{0};
            s->non_ascii = !(from && from->non_ascii);
            return objc::autorelease_object(s);
        });
    }

    // --- NSString ------------------------------------------------------------------------------------------------
    {
        ObjcClass* s = g_cls_nsstring;
        AM(s, "containsString:", +[](void* self, SEL, void* other) -> bool {
            return other && find16(cf_string_utf16(self), cf_string_utf16(other), 0, {0, kNsNotFound}).location != kNsNotFound;
        });
        AM(s, "localizedCaseInsensitiveContainsString:", +[](void* self, SEL, void* other) -> bool {
            return other && find16(cf_string_utf16(self), cf_string_utf16(other), kCaseInsensitive, {0, kNsNotFound}).location != kNsNotFound;
        });
        AM(s, "localizedStandardContainsString:", +[](void* self, SEL, void* other) -> bool {
            return other && find16(cf_string_utf16(self), cf_string_utf16(other), kCaseInsensitive, {0, kNsNotFound}).location != kNsNotFound;
        });
        M(s, "rangeOfString:options:range:", +[](void* self, SEL, void* other, uint64_t opts, uint64_t loc, uint64_t len) -> NsRange {
            return find16(cf_string_utf16(self), cf_string_utf16(other), opts, {loc, len});
        });
        AM(s, "rangeOfCharacterFromSet:", +[](void* self, SEL, void* set) -> NsRange {
            const std::u16string t = cf_string_utf16(self);
            for (size_t i = 0; i < t.size(); ++i) {
                if (in_set(char_set_of(set), t[i])) return {i, 1};
            }
            return {kNsNotFound, 0};
        });
        static NsRange (*const first_of)(void*, void*, uint64_t, NsRange) = +[](void* self, void* set, uint64_t opts, NsRange in) -> NsRange {
            const std::u16string t = cf_string_utf16(self);
            const CharSetObj* cs = char_set_of(set);
            in = clamp_range(in, t.size());
            for (uint64_t n = 0; n < in.length; ++n) {
                const uint64_t i = in.location + (opts & kBackwards ? in.length - 1 - n : n);
                if (in_set(cs, t[i])) return {i, 1};
            }
            return {kNsNotFound, 0};
        };
        AM(s, "rangeOfCharacterFromSet:options:", +[](void* self, SEL, void* set, uint64_t opts) -> NsRange {
            return first_of(self, set, opts, {0, kNsNotFound});
        });
        AM(s, "rangeOfCharacterFromSet:options:range:", +[](void* self, SEL, void* set, uint64_t opts, uint64_t loc, uint64_t len) -> NsRange {
            return first_of(self, set, opts, {loc, len});
        });
        AM(s, "compare:options:", +[](void* self, SEL, void* other, uint64_t opts) -> int64_t {
            return compare16(cf_string_utf16(self), cf_string_utf16(other), opts);
        });
        AM(s, "compare:options:range:", +[](void* self, SEL, void* other, uint64_t opts, uint64_t loc, uint64_t len) -> int64_t {
            const std::u16string t = cf_string_utf16(self);
            const NsRange r = clamp_range({loc, len}, t.size());
            return compare16(t.substr(r.location, r.length), cf_string_utf16(other), opts);
        });
        AM(s, "localizedStandardCompare:", +[](void* self, SEL, void* other) -> int64_t {
            return compare16(cf_string_utf16(self), cf_string_utf16(other), kCaseInsensitive | kNumeric);
        });
        AM(s, "localizedCaseInsensitiveCompare:", +[](void* self, SEL, void* other) -> int64_t {
            return compare16(cf_string_utf16(self), cf_string_utf16(other), kCaseInsensitive);
        });
        AM(s, "isCaseInsensitiveLike:", +[](void* self, SEL, void* other) -> bool {
            return other && like16(cf_string_utf16(self), cf_string_utf16(other));
        });
        AM(s, "localizedCompare:", +[](void* self, SEL, void* other) -> int64_t {
            return compare16(cf_string_utf16(self), cf_string_utf16(other), 0);
        });
        AM(s, "stringByReplacingCharactersInRange:withString:", +[](void* self, SEL, uint64_t loc, uint64_t len, void* with) -> void* {
            std::u16string t = cf_string_utf16(self);
            const NsRange r = clamp_range({loc, len}, t.size());
            t.replace(r.location, r.length, cf_string_utf16(with));
            return text16(t);
        });
        AM(s, "stringByReplacingOccurrencesOfString:withString:options:range:", +[](void* self, SEL, void* what, void* with, uint64_t opts, uint64_t loc, uint64_t len) -> void* {
            std::u16string t = cf_string_utf16(self);
            const std::u16string w = cf_string_utf16(what), by = cf_string_utf16(with);
            NsRange r = clamp_range({loc, len}, t.size());
            if (w.empty()) return text16(t);
            std::u16string out = t.substr(0, r.location);
            size_t at = r.location;
            const size_t end = r.location + r.length;
            while (at < end) {
                const NsRange hit = find16(t, w, opts & ~kBackwards, {at, end - at});
                if (hit.location == kNsNotFound) break;
                out += t.substr(at, hit.location - at) + by;
                at = hit.location + hit.length;
                if (opts & kAnchored) break;
            }
            out += t.substr(at);
            return text16(out);
        });
        AM(s, "componentsSeparatedByCharactersInSet:", +[](void* self, SEL, void* set) -> void* {
            const std::u16string t = cf_string_utf16(self);
            const CharSetObj* cs = char_set_of(set);
            auto* r = new_owning_array();
            size_t start = 0;
            for (size_t i = 0; i <= t.size(); ++i) {
                if (i < t.size() && !in_set(cs, t[i])) continue;
                void* part = make_nsstring(utf16_to_utf8(t.data() + start, i - start));
                arr_insert(r, r->items.size(), part);
                release_any(part);
                start = i + 1;
            }
            return objc::autorelease_fresh(r);
        });
        AM(s, "enumerateLinesUsingBlock:", +[](void* self, SEL, void* blk) {
            if (!blk) return;
            const std::string t = cf_string_utf8(self);
            bool stop = false;
            for (size_t at = 0; at < t.size() && !stop;) {
                size_t end = t.find_first_of("\r\n", at);
                if (end == std::string::npos) end = t.size();
                objc::AutoreleasePoolScope pool;
                invoke_block(blk, new_text(t.substr(at, end - at)), &stop);
                at = end + (t.compare(end, 2, "\r\n") == 0 ? 2 : 1);
            }
        });
        AM(s, "capitalizedString", +[](void* self, SEL) -> void* {
            std::u16string t = cf_string_utf16(self);
            bool word = false;
            for (char16_t& c : t) {
                const bool letter = std::iswalnum(c);
                c = letter && !word ? static_cast<char16_t>(std::towupper(c)) : static_cast<char16_t>(std::towlower(c));
                word = letter;
            }
            return text16(t);
        });
        AM(s, "stringByPaddingToLength:withString:startingAtIndex:", +[](void* self, SEL, uint64_t n, void* pad, uint64_t from) -> void* {
            std::u16string t = cf_string_utf16(self);
            const std::u16string p = cf_string_utf16(pad);
            if (t.size() >= n) return text16(t.substr(0, n));
            for (size_t i = from; t.size() < n && !p.empty(); ++i) t += p[i % p.size()];
            return text16(t);
        });
        AM(s, "getCharacters:range:", +[](void* self, SEL, char16_t* out, uint64_t loc, uint64_t len) {
            std::u16string made;
            const std::u16string_view t = string_units(self, made);
            const NsRange r = clamp_range({loc, len}, t.size());
            if (out) std::memcpy(out, t.data() + r.location, r.length * 2);
        });
        AM(s, "getCharacters:", +[](void* self, SEL, char16_t* out) {
            const std::u16string t = cf_string_utf16(self);
            if (out) std::memcpy(out, t.data(), t.size() * 2);
        });
        ACM(s, "stringWithCharacters:length:", +[](ObjcClass*, SEL, const char16_t* p, uint64_t n) -> void* {
            return new_text(p ? utf16_to_utf8(p, n) : std::string());
        });
        AM(s, "stringByAppendingPathExtension:", +[](void* self, SEL, void* ext) -> void* {
            std::string t = cf_string_utf8(self);
            while (t.size() > 1 && t.back() == '/') t.pop_back();
            const std::string e = cf_string_utf8(ext);
            return new_text(e.empty() ? t : t + "." + e);
        });
        ACM(s, "pathWithComponents:", MLR_READING_CONTAINERS(+[](ObjcClass*, SEL, CFArrayObj* parts) -> void* {
            std::string t;
            for (void* p : parts ? parts->items : std::vector<void*>()) {
                const std::string c = cf_string_utf8(p);
                if (c == "/") {
                    t = "/";
                    continue;
                }
                t = t.empty() ? c : join(t, c);
            }
            return new_text(t);
        }));
        // Contents of files and web addresses. The encoding asked for is the one the bytes are read as.
        static void* (*const string_from)(void*, uint64_t, void**) = +[](void* where, uint64_t enc, void** error) -> void* {
            std::vector<uint8_t> bytes;
            if (!read_location(where, &bytes, error)) return nullptr;
            std::string text;
            if (!decode_bytes(bytes.data(), bytes.size(), enc ? enc : 4, &text)) {
                set_cocoa_error(error, 261, "The file \xE2\x80\x9C" + host_path(where) + "\xE2\x80\x9D couldn\xE2\x80\x99t be read in the encoding asked for.");
                return nullptr;
            }
            return objc::fresh_objects_freed() ? made_string(text) : new_text(text);
        };
        for (const char* sel : {"stringWithContentsOfFile:encoding:error:", "stringWithContentsOfURL:encoding:error:"}) {
            ACM(s, sel, +[](ObjcClass*, SEL, void* where, uint64_t enc, void** error) -> void* { return string_from(where, enc, error); });
        }
        for (const char* sel : {"stringWithContentsOfFile:usedEncoding:error:", "stringWithContentsOfURL:usedEncoding:error:"}) {
            ACM(s, sel, +[](ObjcClass*, SEL, void* where, uint64_t* used, void** error) -> void* {
                if (used) *used = 4;  // NSUTF8StringEncoding
                return string_from(where, 4, error);
            });
        }
        for (const char* sel : {"initWithContentsOfFile:encoding:error:", "initWithContentsOfURL:encoding:error:"}) {
            AM(s, sel, +[](void* self, SEL, void* where, uint64_t enc, void** error) -> void* {
                void* made = string_from(where, enc, error);
                if (!made) {
                    release_any(self);
                    return nullptr;
                }
                return str_init(self, cf_string_utf8(made));
            });
        }
        for (const char* sel : {"writeToFile:atomically:encoding:error:", "writeToURL:atomically:encoding:error:"}) {
            AM(s, sel, +[](void* self, SEL, void* where, bool atomic, uint64_t enc, void** error) -> bool {
                std::string bytes;
                if (!encode_string(cf_string_utf8(self), enc, &bytes)) {
                    set_cocoa_error(error, 517, "The text can\xE2\x80\x99t be written in the encoding asked for.");
                    return false;
                }
                return write_location(where, bytes.data(), bytes.size(), atomic, error);
            });
        }
    }

    // The methods of the containers are registered so that they also serve a program's own kinds (frameworks_foreign.inl).
#undef M
#undef CM
#undef AM
#undef ACM
#define M(cls, sel, ...) MLR_CONTAINER_METHOD(cls, sel, __VA_ARGS__)
#define CM(cls, sel, ...) objc::register_class_method(cls, sel, MLR_READING_CONTAINERS(__VA_ARGS__))
#define AM(cls, sel, ...) do { if ((cls) && !chain_has(cls, sel)) MLR_CONTAINER_METHOD(cls, sel, __VA_ARGS__); } while (0)
#define ACM(cls, sel, ...) add_class_method(cls, sel, MLR_READING_CONTAINERS(__VA_ARGS__))
    // --- NSArray / NSMutableArray --------------------------------------------------------------------------------
    {
        ObjcClass* a = g_cls_nsarray;
        ObjcClass* ma = g_cls_nsmutable_array;
        AM(a, "enumerateObjectsUsingBlock:", +[](CFArrayObj* self, SEL, void* blk) {
            if (!self || !blk) return;
            const std::vector<void*> items = self->items;
            bool stop = false;
            for (size_t i = 0; i < items.size() && !stop; ++i) invoke_block(blk, items[i], static_cast<uint64_t>(i), &stop);
        });
        AM(a, "enumerateObjectsWithOptions:usingBlock:", +[](CFArrayObj* self, SEL, uint64_t opts, void* blk) {
            if (!self || !blk) return;
            const std::vector<void*> items = self->items;
            bool stop = false;
            const bool back = opts & 2;  // NSEnumerationReverse (concurrent ones run one after another here)
            for (size_t k = 0; k < items.size() && !stop; ++k) {
                const size_t i = back ? items.size() - 1 - k : k;
                invoke_block(blk, items[i], static_cast<uint64_t>(i), &stop);
            }
        });
        AM(a, "indexOfObjectPassingTest:", +[](CFArrayObj* self, SEL, void* blk) -> uint64_t {
            if (!self || !blk) return kNsNotFound;
            const std::vector<void*> items = self->items;
            bool stop = false;
            for (size_t i = 0; i < items.size() && !stop; ++i) {
                if (call_block<bool>(blk, items[i], static_cast<uint64_t>(i), &stop)) return i;
            }
            return kNsNotFound;
        });
        AM(a, "indexOfObjectIdenticalTo:", +[](CFArrayObj* self, SEL, void* o) -> uint64_t {
            if (!self) return kNsNotFound;
            const auto it = std::find(self->items.begin(), self->items.end(), o);
            return it == self->items.end() ? kNsNotFound : static_cast<uint64_t>(it - self->items.begin());
        });
        AM(a, "reverseObjectEnumerator", +[](CFArrayObj* self, SEL) -> void* {
            auto* r = new_owning_array();
            if (self) {
                for (auto it = self->items.rbegin(); it != self->items.rend(); ++it) arr_insert(r, r->items.size(), *it);
            }
            return new_enumerator(r);
        });
        AM(a, "subarrayWithRange:", +[](CFArrayObj* self, SEL, uint64_t loc, uint64_t len) -> void* {
            auto* r = new_owning_array();
            if (self) {
                const NsRange g = clamp_range({loc, len}, self->items.size());
                for (uint64_t i = g.location; i < g.location + g.length; ++i) arr_insert(r, r->items.size(), self->items[i]);
            }
            return handed_out(r);
        });
        static void (*const sort_by_selector)(std::vector<void*>&, SEL) = +[](std::vector<void*>& v, SEL sel) {
            std::stable_sort(v.begin(), v.end(), [sel](void* x, void* y) {
                return reinterpret_cast<int64_t (*)(void*, SEL, void*)>(objc::mlr_objc_msgSend)(x, sel, y) < 0;
            });
        };
        AM(a, "sortedArrayUsingSelector:", +[](CFArrayObj* self, SEL, SEL sel) -> void* {
            auto* r = new_owning_array();
            if (self) {
                std::vector<void*> v = self->items;
                if (sel) sort_by_selector(v, sel);
                for (void* o : v) arr_insert(r, r->items.size(), o);
            }
            return handed_out(r);
        });
        AM(a, "sortedArrayUsingFunction:context:", +[](CFArrayObj* self, SEL, int64_t (*order)(void*, void*, void*), void* context) -> void* {
            auto* r = new_owning_array();
            if (self) {
                std::vector<void*> v = self->items;
                if (order) std::stable_sort(v.begin(), v.end(), [&](void* x, void* y) { return order(x, y, context) < 0; });
                for (void* o : v) arr_insert(r, r->items.size(), o);
            }
            return handed_out(r);
        });
        AM(ma, "sortUsingSelector:", +[](CFArrayObj* self, SEL, SEL sel) {
            if (self && sel) sort_by_selector(self->items, sel);
        });
        AM(a, "makeObjectsPerformSelector:", +[](CFArrayObj* self, SEL, SEL sel) {
            if (!self || !sel) return;
            for (void* o : std::vector<void*>(self->items)) objc::mlr_objc_msgSend(o, sel);
        });
        AM(a, "makeObjectsPerformSelector:withObject:", +[](CFArrayObj* self, SEL, SEL sel, void* arg) {
            if (!self || !sel) return;
            for (void* o : std::vector<void*>(self->items)) objc::mlr_objc_msgSend(o, sel, arg);
        });
        AM(a, "filteredArrayUsingPredicate:", +[](CFArrayObj* self, SEL, void* pred) -> void* {
            auto* r = new_owning_array();
            for (void* o : self ? std::vector<void*>(self->items) : std::vector<void*>()) {
                if (fw_msg<bool>(pred, "evaluateWithObject:", o)) arr_insert(r, r->items.size(), o);
            }
            return handed_out(r);
        });
        AM(a, "lastIndexOfObject:", +[](CFArrayObj* self, SEL, void* o) -> uint64_t {
            for (size_t i = self ? self->items.size() : 0; i-- > 0;) {
                if (objects_equal(self->items[i], o)) return i;
            }
            return kNsNotFound;
        });
        AM(ma, "removeObjectsInRange:", +[](CFArrayObj* self, SEL, uint64_t loc, uint64_t len) {
            if (!self) return;
            const NsRange g = clamp_range({loc, len}, self->items.size());
            arr_erase(self, g.location, g.location + g.length);
        });
        AM(ma, "removeObjectsInArray:", +[](CFArrayObj* self, SEL, CFArrayObj* other) {
            if (!self || !other) return;
            const std::vector<void*> gone = other->items;
            arr_erase_if(self, [&](void* x) {
                return std::any_of(gone.begin(), gone.end(), [&](void* g) { return objects_equal(x, g); });
            });
        });
        AM(ma, "removeObjectIdenticalTo:", +[](CFArrayObj* self, SEL, void* o) {
            if (self) arr_erase_if(self, [o](void* x) { return x == o; });
        });
        AM(ma, "exchangeObjectAtIndex:withObjectAtIndex:", +[](CFArrayObj* self, SEL, uint64_t i, uint64_t j) {
            if (self && i < self->items.size() && j < self->items.size()) std::swap(self->items[i], self->items[j]);
        });
        AM(ma, "setArray:", +[](CFArrayObj* self, SEL, CFArrayObj* other) {
            if (!self) return;
            const std::vector<void*> keep = other ? other->items : std::vector<void*>();
            for (void* o : keep) retain_any(o);
            arr_erase(self, 0, self->items.size());
            for (void* o : keep) {
                arr_insert(self, self->items.size(), o);
                release_any(o);
            }
        });
        AM(ma, "insertObjects:atIndexes:", +[](CFArrayObj*, SEL, void*, void*) {
            MLR_LOGW(kTag, "-[NSMutableArray insertObjects:atIndexes:]: NSIndexSet is not here, nothing inserted");
        });
        // The core's enumerator walks an array: a for-in loop over one gets what is left.
        if (ObjcClass* en = objc::lookup_class("NSEnumerator")) {
            g_cls_owning_enum = cls_or_new("MLROwningEnumerator", en, sizeof(OwningEnumObj));
            AM(en, "countByEnumeratingWithState:objects:count:", +[](OwningEnumObj* e, SEL, FastEnumState* st, void**, size_t) -> size_t {
                if (!e || !st || st->state != 0 || !e->arr || e->idx >= e->arr->items.size()) return 0;
                st->state = 1;
                st->items = e->arr->items.data() + e->idx;
                st->mutations = &g_no_mutations;
                const size_t n = e->arr->items.size() - e->idx;
                e->idx = e->arr->items.size();
                return n;
            });
            g_cls_dir_enum = cls_or_new("NSDirectoryEnumerator", en, sizeof(OwningEnumObj));
            // One object at a time: a for-in loop asks -level (and -skipDescendants) about the one it is at.
            M(g_cls_dir_enum, "countByEnumeratingWithState:objects:count:", +[](OwningEnumObj* e, SEL, FastEnumState* st, void**, size_t) -> size_t {
                if (!e || !st || !e->arr || e->idx >= e->arr->items.size()) return 0;
                st->state = 1;
                st->items = e->arr->items.data() + e->idx++;
                st->mutations = &g_no_mutations;
                return 1;
            });
            // What was handed out last is a folder: what lies in it is skipped.
            for (const char* sel : {"skipDescendants", "skipDescendents"}) {
                M(g_cls_dir_enum, sel, +[](OwningEnumObj* e, SEL) {
                    if (!e || !e->arr || e->idx == 0) return;
                    const std::string last = cf_string_utf8(e->arr->items[e->idx - 1]) + "/";
                    while (e->idx < e->arr->items.size() && cf_string_utf8(e->arr->items[e->idx]).rfind(last, 0) == 0) ++e->idx;
                });
            }
            M(g_cls_dir_enum, "level", +[](OwningEnumObj* e, SEL) -> uint64_t {
                if (!e || !e->arr || e->idx == 0) return 0;
                const std::string last = cf_string_utf8(e->arr->items[e->idx - 1]);
                return static_cast<uint64_t>(std::count(last.begin(), last.end(), '/')) + 1 - e->above;
            });
            M(g_cls_dir_enum, "fileAttributes", +[](OwningEnumObj* e, SEL) -> void* {
                if (!e || !e->arr || e->idx == 0) return nullptr;
                const std::string last = cf_string_utf8(e->arr->items[e->idx - 1]);
                return file_attributes(e->base ? join(*e->base, last) : darwin::remap_darwin_path(last.c_str()));
            });
            M(g_cls_dir_enum, "directoryAttributes", +[](OwningEnumObj* e, SEL) -> void* {
                return e && e->base ? file_attributes(*e->base) : nullptr;
            });
        }
    }

    // --- NSDictionary / NSMutableDictionary ----------------------------------------------------------------------
    {
        ObjcClass* d = g_cls_nsdict;
        AM(d, "countByEnumeratingWithState:objects:count:", &dict_fast_enum);
        AM(d, "enumerateKeysAndObjectsUsingBlock:", +[](CFDictObj* self, SEL, void* blk) {
            if (!self || !blk) return;
            std::vector<std::pair<std::string, void*>> items(self->kv.begin(), self->kv.end());
            bool stop = false;
            for (size_t i = 0; i < items.size() && !stop; ++i) {
                objc::AutoreleasePoolScope pool;
                void* key = key_object(self->kv, items[i].first);
                if (key_is_made(key)) objc::autorelease_fresh(static_cast<ObjcObject*>(key));
                invoke_block(blk, key, items[i].second, &stop);
            }
        });
        AM(d, "enumerateKeysAndObjectsWithOptions:usingBlock:", +[](CFDictObj* self, SEL, uint64_t, void* blk) {
            fw_msg<void>(self, "enumerateKeysAndObjectsUsingBlock:", blk);
        });
        AM(d, "keyEnumerator", +[](CFDictObj* self, SEL) -> void* {
            auto* r = new_owning_array();
            for (const auto& kv : self ? self->kv : DictStore()) {
                void* key = key_object(self->kv, kv.first);
                arr_insert(r, r->items.size(), key);
                if (key_is_made(key)) release_any(key);
            }
            return new_enumerator(r);
        });
        AM(d, "objectEnumerator", +[](CFDictObj* self, SEL) -> void* {
            auto* r = new_owning_array();
            for (const auto& kv : self ? self->kv : DictStore()) arr_insert(r, r->items.size(), kv.second);
            return new_enumerator(r);
        });
        AM(d, "initWithDictionary:", +[](CFDictObj* self, SEL, CFDictObj* other) -> void* {
            if (!self) return nullptr;
            nsdict_init(self, nullptr);
            own_if_mutable(self);
            if (other && cf_kind_of(other) == CfKind::kDictionary) {
                for (const auto& kv : other->kv) dict_put(self, kv.first, kv.second, other->kv.held_key(kv.first));
            }
            return self;
        });
        AM(d, "initWithDictionary:copyItems:", +[](CFDictObj* self, SEL, CFDictObj* other, bool) -> void* {
            return fw_msg(self, "initWithDictionary:", static_cast<void*>(other));
        });
        AM(d, "isEqualToDictionary:", +[](CFDictObj* self, SEL, CFDictObj* other) -> bool {
            if (self == other) return true;
            if (!self || !other || cf_kind_of(other) != CfKind::kDictionary || self->kv.size() != other->kv.size()) return false;
            for (const auto& [k, v] : self->kv) {
                const auto it = other->kv.find(k);
                if (it == other->kv.end() || !(it->second == v || objects_equal(it->second, v))) return false;
            }
            return true;
        });
        AM(d, "keysOfEntriesPassingTest:", +[](CFDictObj* self, SEL, void* blk) -> void* {
            std::vector<void*> keys;
            bool stop = false;
            for (const auto& kv : self ? self->kv : DictStore()) {
                if (stop) break;
                void* key = key_object(self->kv, kv.first);
                if (key_is_made(key)) objc::autorelease_fresh(static_cast<ObjcObject*>(key));
                if (call_block<bool>(blk, key, kv.second, &stop)) keys.push_back(key);
            }
            return set_with(g_cls_nsset, keys);
        });
        AM(g_cls_nsmutable_dict, "setDictionary:", +[](CFDictObj* self, SEL, CFDictObj* other) {
            if (!self) return;
            const DictStore keep = other && cf_kind_of(other) == CfKind::kDictionary ? other->kv : DictStore();
            for (const auto& kv : keep) retain_any(kv.second);
            dict_clear(self);
            for (const auto& [k, v] : keep) {
                dict_put(self, k, v, keep.held_key(k));
                release_any(v);
            }
        });
        AM(g_cls_nsmutable_dict, "removeObjectsForKeys:", +[](CFDictObj* self, SEL, CFArrayObj* keys) {
            for (void* k : self && keys ? keys->items : std::vector<void*>()) dict_erase(self, object_key(self->kv, k));
        });
    }

    // --- NSSet / NSMutableSet ------------------------------------------------------------------------------------
    {
        g_cls_nsset = cls_or_new("NSSet", nsobj, sizeof(SetObj));
        g_cls_nsmutableset = cls_or_new("NSMutableSet", g_cls_nsset, sizeof(SetObj));
        ObjcClass* s = g_cls_nsset;
        ObjcClass* ms = g_cls_nsmutableset;
        objc::set_storage_class(s, {"count", "member:", "objectEnumerator"});
        for (ObjcClass* c : {s, ms}) {
            CM(c, "alloc", +[](ObjcClass* cls, SEL) -> void* { return new_set(cls); });
            CM(c, "allocWithZone:", +[](ObjcClass* cls, SEL, void*) -> void* { return new_set(cls); });
        }
        CM(s, "set", +[](ObjcClass* c, SEL) -> void* { return set_with(c, {}); });
        CM(ms, "setWithCapacity:", +[](ObjcClass* c, SEL, uint64_t) -> void* { return set_with(c, {}); });
        CM(s, "setWithObject:", +[](ObjcClass* c, SEL, void* o) -> void* { return set_with(c, {o}); });
        CM(s, "setWithArray:", +[](ObjcClass* c, SEL, void* a) -> void* { return set_with(c, objects_of(a)); });
        CM(s, "setWithSet:", +[](ObjcClass* c, SEL, void* o) -> void* { return set_with(c, objects_of(o)); });
        CM(s, "setWithObjects:count:", +[](ObjcClass* c, SEL, void* const* objs, uint64_t n) -> void* {
            return set_with(c, objs ? std::vector<void*>(objs, objs + n) : std::vector<void*>());
        });
        CM(s, "setWithObjects:", &mlr_fw_set_with_objects);
    nil_ended(&mlr_fw_set_with_objects);
        M(s, "init", +[](SetObj* self, SEL) -> void* {
            if (self) set_items(self);
            return self;
        });
        M(ms, "initWithCapacity:", +[](SetObj* self, SEL, uint64_t) -> void* {
            if (self) set_items(self);
            return self;
        });
        for (const char* sel : {"initWithArray:", "initWithSet:"}) {
            M(s, sel, +[](SetObj* self, SEL, void* from) -> void* {
                for (void* o : objects_of(from)) set_add(self, o);
                return self;
            });
        }
        M(s, "initWithObjects:count:", +[](SetObj* self, SEL, void* const* objs, uint64_t n) -> void* {
            for (uint64_t i = 0; objs && i < n; ++i) set_add(self, objs[i]);
            return self;
        });
        M(s, "count", +[](SetObj* self, SEL) -> uint64_t { return self ? set_items(self).size() : 0; });
        M(s, "member:", +[](SetObj* self, SEL, void* o) -> void* { return set_member(self, o); });
        M(s, "containsObject:", +[](SetObj* self, SEL, void* o) -> bool { return set_member(self, o) != nullptr; });
        M(s, "anyObject", +[](SetObj* self, SEL) -> void* {
            return self && !set_items(self).empty() ? set_items(self).begin()->second : nullptr;
        });
        M(s, "allObjects", +[](SetObj* self, SEL) -> void* {
            auto* r = new_owning_array();
            for (void* o : objects_of(self)) arr_insert(r, r->items.size(), o);
            return objc::autorelease_made(r);
        });
        M(s, "objectEnumerator", +[](SetObj* self, SEL) -> void* {
            auto* r = new_owning_array();
            for (void* o : objects_of(self)) arr_insert(r, r->items.size(), o);
            return new_enumerator(r);
        });
        M(s, "countByEnumeratingWithState:objects:count:", +[](SetObj* self, SEL, FastEnumState* st, void**, size_t) -> size_t {
            if (!self || !st || st->state != 0) return 0;
            if (!self->snapshot) self->snapshot = new std::vector<void*>();
            set_items(self);  // the object's dtor frees the snapshot too
            *self->snapshot = objects_of(self);
            st->state = 1;
            st->items = self->snapshot->data();
            st->mutations = &g_no_mutations;
            return self->snapshot->size();
        });
        M(s, "enumerateObjectsUsingBlock:", +[](SetObj* self, SEL, void* blk) {
            if (!blk) return;
            bool stop = false;
            for (void* o : objects_of(self)) {
                if (stop) break;
                invoke_block(blk, o, &stop);
            }
        });
        M(s, "enumerateObjectsWithOptions:usingBlock:", +[](SetObj* self, SEL, uint64_t, void* blk) {
            fw_msg<void>(self, "enumerateObjectsUsingBlock:", blk);
        });
        M(s, "objectsPassingTest:", +[](SetObj* self, SEL, void* blk) -> void* {
            std::vector<void*> out;
            bool stop = false;
            for (void* o : objects_of(self)) {
                if (stop) break;
                if (call_block<bool>(blk, o, &stop)) out.push_back(o);
            }
            return set_with(g_cls_nsset, out);
        });
        M(s, "makeObjectsPerformSelector:", +[](SetObj* self, SEL, SEL sel) {
            for (void* o : objects_of(self)) objc::mlr_objc_msgSend(o, sel);
        });
        M(s, "isSubsetOfSet:", +[](SetObj* self, SEL, void* other) -> bool {
            for (void* o : objects_of(self)) {
                if (!is_set(other) || !member_of(other, o)) return false;
            }
            return true;
        });
        M(s, "intersectsSet:", +[](SetObj* self, SEL, void* other) -> bool {
            for (void* o : objects_of(self)) {
                if (is_set(other) && member_of(other, o)) return true;
            }
            return false;
        });
        M(s, "isEqualToSet:", +[](SetObj* self, SEL, void* other) -> bool {
            if (self == other) return true;
            if (!is_set(other) || objects_of(self).size() != objects_of(other).size()) return false;
            return fw_msg<bool>(self, "isSubsetOfSet:", other);
        });
        M(s, "isEqual:", +[](SetObj* self, SEL, void* other) -> bool { return is_set(other) && fw_msg<bool>(self, "isEqualToSet:", other); });
        M(s, "hash", +[](SetObj* self, SEL) -> uint64_t { return self ? set_items(self).size() : 0; });
        M(s, "setByAddingObject:", +[](SetObj* self, SEL, void* o) -> void* {
            std::vector<void*> v = objects_of(self);
            v.push_back(o);
            return set_with(g_cls_nsset, v);
        });
        M(s, "setByAddingObjectsFromArray:", +[](SetObj* self, SEL, void* a) -> void* {
            std::vector<void*> v = objects_of(self);
            for (void* o : objects_of(a)) v.push_back(o);
            return set_with(g_cls_nsset, v);
        });
        M(s, "setByAddingObjectsFromSet:", +[](SetObj* self, SEL, void* other) -> void* {
            std::vector<void*> v = objects_of(self);
            for (void* o : objects_of(other)) v.push_back(o);
            return set_with(g_cls_nsset, v);
        });
        for (const char* sel : {"copy", "copyWithZone:"}) {
            M(s, sel, +[](SetObj* self, SEL) -> void* {
                SetObj* c = new_set(g_cls_nsset);
                for (void* o : objects_of(self)) set_add(c, o);
                return c;
            });
        }
        for (const char* sel : {"mutableCopy", "mutableCopyWithZone:"}) {
            M(s, sel, +[](SetObj* self, SEL) -> void* {
                SetObj* c = new_set(g_cls_nsmutableset);
                for (void* o : objects_of(self)) set_add(c, o);
                return c;
            });
        }
        M(s, "description", +[](SetObj* self, SEL) -> void* {
            std::string t = "{(";
            for (void* o : objects_of(self)) t += (t.size() > 2 ? ", " : "") + ns_describe(o);
            return new_text(t + ")}");
        });
        M(ms, "addObject:", +[](SetObj* self, SEL, void* o) { set_add(self, o); });
        M(ms, "removeObject:", +[](SetObj* self, SEL, void* o) { set_remove(self, o); });
        M(ms, "removeAllObjects", +[](SetObj* self, SEL) {
            if (self) set_clear(self);
        });
        M(ms, "addObjectsFromArray:", +[](SetObj* self, SEL, void* a) {
            for (void* o : objects_of(a)) set_add(self, o);
        });
        M(ms, "unionSet:", +[](SetObj* self, SEL, void* other) {
            for (void* o : objects_of(other)) set_add(self, o);
        });
        M(ms, "minusSet:", +[](SetObj* self, SEL, void* other) {
            for (void* o : objects_of(other)) set_remove(self, o);
        });
        M(ms, "intersectSet:", +[](SetObj* self, SEL, void* other) {
            for (void* o : objects_of(self)) {
                if (!is_set(other) || !member_of(other, o)) set_remove(self, o);
            }
        });
        M(ms, "setSet:", +[](SetObj* self, SEL, void* other) {
            const std::vector<void*> keep = objects_of(other);
            for (void* o : keep) retain_any(o);
            if (self) set_clear(self);
            for (void* o : keep) {
                set_add(self, o);
                release_any(o);
            }
        });
        // Its own -allObjects: a set (an array, an enumerator) for NSArray's +arrayWithArray: callers that pass a set.
        ACM(g_cls_nsarray, "arrayWithSet:", +[](ObjcClass*, SEL, void* set) -> void* {
            auto* r = new_owning_array();
            for (void* o : objects_of(set)) arr_insert(r, r->items.size(), o);
            return handed_out(r);
        });
    }

    register_pointer_tables();  // needs the sets
    register_small_classes();
    register_ordered_set();

    // --- NSPredicate with a block --------------------------------------------------------------------------------
    if (ObjcClass* pred = objc::lookup_class("NSPredicate")) {
        struct BlockPredicateObj : ObjcObject {
            void* block;  // a copy
        };
        static ObjcClass* const s_block_pred = cls_or_new("MLRBlockPredicate", pred, sizeof(BlockPredicateObj));
        ACM(pred, "predicateWithBlock:", +[](ObjcClass*, SEL, void* blk) -> void* {
            auto* p = static_cast<BlockPredicateObj*>(objc::alloc_object(s_block_pred, sizeof(BlockPredicateObj)));
            p->block = blk ? darwin_Block_copy(blk) : nullptr;
            objc::set_object_dtor(p, +[](ObjcObject* o) {
                if (void* b = static_cast<BlockPredicateObj*>(o)->block) darwin_Block_release(b);
            });
            return objc::autorelease_object(p);
        });
        M(s_block_pred, "evaluateWithObject:", +[](BlockPredicateObj* self, SEL, void* o) -> bool {
            return self && self->block && call_block<bool>(self->block, o, static_cast<void*>(nullptr));
        });
        // Not a predicate of a format: NSPredicate's own -predicateFormat would read a text this object does not hold.
        M(s_block_pred, "predicateFormat", +[](BlockPredicateObj*, SEL) -> void* { return new_text("BLOCKPREDICATE"); });
        M(s_block_pred, "evaluateWithObject:substitutionVariables:", +[](BlockPredicateObj* self, SEL, void* o, void* vars) -> bool {
            return self && self->block && call_block<bool>(self->block, o, vars);
        });
        // A predicate of a format: "SELF <operator> <text>" on a string (self_predicate); another one is not evaluated
        // here: everything passes it, and the log says so once.
        AM(pred, "evaluateWithObject:", +[](PredicateObj* self, SEL, void* o) -> bool {
            bool yes = true;
            if (self && cf_kind_of(o) == CfKind::kString && self_predicate(self->text, cf_string_utf8(o), &yes)) return yes;
            static std::atomic<bool> s_told{false};
            if (!s_told.exchange(true)) {
                MLR_LOGW(kTag, "-[NSPredicate evaluateWithObject:] '%s' is not evaluated here, every object passes",
                         cf_string_utf8(fw_msg(self, "predicateFormat")).c_str());
            }
            return true;
        });
    }

    // --- NSData --------------------------------------------------------------------------------------------------
    {
        ObjcClass* d = g_cls_nsdata;
        static void* (*const data_from)(void*, void**) = +[](void* where, void** error) -> void* {
            std::vector<uint8_t> bytes;
            if (!read_location(where, &bytes, error)) return nullptr;
            auto* data = static_cast<CFDataObj*>(objc::alloc_object(g_cls_nsdata, sizeof(CFDataObj)));
            new (&data->bytes) std::vector<uint8_t>(std::move(bytes));
            objc::set_object_dtor(data, &cf_data_obj_dtor);
            return objc::autorelease_fresh(data);
        };
        for (const char* sel : {"dataWithContentsOfFile:", "dataWithContentsOfURL:"}) {
            ACM(d, sel, +[](ObjcClass*, SEL, void* where) -> void* { return data_from(where, nullptr); });
        }
        for (const char* sel : {"dataWithContentsOfFile:options:error:", "dataWithContentsOfURL:options:error:"}) {
            ACM(d, sel, +[](ObjcClass*, SEL, void* where, uint64_t, void** error) -> void* { return data_from(where, error); });
        }
        static void* (*const init_from)(void*, const std::vector<uint8_t>&) = +[](void* self, const std::vector<uint8_t>& bytes) -> void* {
            auto* data = static_cast<CFDataObj*>(self);
            if (!data) return nullptr;
            new (&data->bytes) std::vector<uint8_t>(bytes);
            objc::set_object_dtor(data, &cf_data_obj_dtor);
            return data;
        };
        for (const char* sel : {"initWithContentsOfFile:", "initWithContentsOfURL:"}) {
            AM(d, sel, +[](void* self, SEL, void* where) -> void* {
                std::vector<uint8_t> bytes;
                if (!read_location(where, &bytes, nullptr)) {
                    release_any(self);
                    return nullptr;
                }
                return init_from(self, bytes);
            });
        }
        for (const char* sel : {"initWithContentsOfFile:options:error:", "initWithContentsOfURL:options:error:"}) {
            AM(d, sel, +[](void* self, SEL, void* where, uint64_t, void** error) -> void* {
                std::vector<uint8_t> bytes;
                if (!read_location(where, &bytes, error)) {
                    release_any(self);
                    return nullptr;
                }
                return init_from(self, bytes);
            });
        }
        AM(d, "initWithData:", +[](void* self, SEL, CFDataObj* other) -> void* {
            objc::vouch_unkept(other);
            return init_from(self, other ? other->bytes : std::vector<uint8_t>());
        });
        ACM(d, "dataWithData:", +[](ObjcClass*, SEL, CFDataObj* other) -> void* {
            objc::vouch_unkept(other);
            return objc::autorelease_fresh(other ? new_data(other->bytes.data(), other->bytes.size()) : new_data(nullptr, 0));
        });
        for (const char* sel : {"writeToFile:atomically:", "writeToURL:atomically:"}) {
            AM(d, sel, +[](CFDataObj* self, SEL, void* where, bool atomic) -> bool {
                objc::vouch_unkept(self);
                return self && write_location(where, self->bytes.data(), self->bytes.size(), atomic, nullptr);
            });
        }
        for (const char* sel : {"writeToFile:options:error:", "writeToURL:options:error:"}) {
            AM(d, sel, +[](CFDataObj* self, SEL, void* where, uint64_t opts, void** error) -> bool {
                objc::vouch_unkept(self);
                return self && write_location(where, self->bytes.data(), self->bytes.size(), (opts & 1) != 0, error);
            });
        }
        AM(d, "getBytes:length:", +[](CFDataObj* self, SEL, void* out, uint64_t n) {
            objc::vouch_unkept(self);  // read, as -bytes
            if (self && out) std::memcpy(out, self->bytes.data(), std::min<uint64_t>(n, self->bytes.size()));
        });
        AM(d, "getBytes:range:", +[](CFDataObj* self, SEL, void* out, uint64_t loc, uint64_t len) {
            objc::vouch_unkept(self);
            if (!self || !out) return;
            const NsRange r = clamp_range({loc, len}, self->bytes.size());
            std::memcpy(out, self->bytes.data() + r.location, r.length);
        });
        AM(d, "getBytes:", +[](CFDataObj* self, SEL, void* out) {
            objc::vouch_unkept(self);
            if (self && out) std::memcpy(out, self->bytes.data(), self->bytes.size());
        });
        AM(d, "enumerateByteRangesUsingBlock:", +[](CFDataObj* self, SEL, void* blk) {
            if (!self || !blk || self->bytes.empty()) return;
            bool stop = false;
            // Block signature: void (^)(const void *bytes, NSRange byteRange, BOOL *stop).
            // On arm64, NSRange (two 64-bit fields) passes in two integer registers (x2, x3) and &stop in x4.
            invoke_block(blk, static_cast<const void*>(self->bytes.data()), static_cast<uint64_t>(0),
                         static_cast<uint64_t>(self->bytes.size()), &stop);
        });
        AM(d, "rangeOfData:options:range:", +[](CFDataObj* self, SEL, CFDataObj* what, uint64_t opts, uint64_t loc, uint64_t len) -> NsRange {
            if (!self || !what || what->bytes.empty()) return {kNsNotFound, 0};
            const NsRange r = clamp_range({loc, len}, self->bytes.size());
            const auto first = self->bytes.begin() + static_cast<ptrdiff_t>(r.location), last = first + static_cast<ptrdiff_t>(r.length);
            if (opts & 2) {  // NSDataSearchBackwards
                const auto it = std::find_end(first, last, what->bytes.begin(), what->bytes.end());
                return it == last ? NsRange{kNsNotFound, 0} : NsRange{static_cast<uint64_t>(it - self->bytes.begin()), what->bytes.size()};
            }
            const auto it = std::search(first, last, what->bytes.begin(), what->bytes.end());
            if (it == last || ((opts & 4) && it != first)) return {kNsNotFound, 0};  // NSDataSearchAnchored
            return {static_cast<uint64_t>(it - self->bytes.begin()), what->bytes.size()};
        });
        // NSDataCompressionAlgorithm: 0 LZFSE, 1 LZ4, 2 LZMA, 3 zlib (a raw deflate stream). Only zlib is here.
        static void* (*const recode)(CFDataObj*, uint64_t, void**, bool) = +[](CFDataObj* self, uint64_t algorithm, void** error, bool pack) -> void* {
            if (error) *error = nullptr;
            std::vector<uint8_t> out;
            const uint8_t* p = self ? self->bytes.data() : nullptr;
            const size_t n = self ? self->bytes.size() : 0;
            const bool ok = algorithm == 3 && (pack ? zip::deflate_raw(p, n, &out) : zip::inflate_raw(p, n, &out));
            if (!ok) {
                MLR_LOGW(kTag, "-[NSData %scompressedDataUsingAlgorithm:%llu]: %s", pack ? "" : "de", static_cast<unsigned long long>(algorithm),
                         algorithm == 3 ? "damaged data" : "only zlib (3) is here");
                set_cocoa_error(error, 256, "The data couldn\xE2\x80\x99t be compressed or decompressed.");
                return nullptr;
            }
            return objc::autorelease_fresh(new_data(out.data(), out.size()));
        };
        AM(d, "compressedDataUsingAlgorithm:error:", +[](CFDataObj* self, SEL, uint64_t a, void** e) -> void* { return recode(self, a, e, true); });
        AM(d, "decompressedDataUsingAlgorithm:error:", +[](CFDataObj* self, SEL, uint64_t a, void** e) -> void* { return recode(self, a, e, false); });
        AM(d, "initWithBase64EncodedString:options:", +[](void* self, SEL, void* text, uint64_t opts) -> void* {
            std::vector<uint8_t> out;
            uint32_t bits = 0;
            int n = 0;
            for (const char c : cf_string_utf8(text)) {
                const int v = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52
                              : c == '+' ? 62 : c == '/' ? 63 : -1;
                if (v < 0) {
                    if (c == '=' || (opts & 1)) continue;  // NSDataBase64DecodingIgnoreUnknownCharacters
                    release_any(self);
                    return nullptr;
                }
                bits = bits << 6 | static_cast<uint32_t>(v);
                if (++n % 4 != 1) out.push_back(static_cast<uint8_t>(bits >> ((4 - n % 4) % 4 * 2)));
            }
            return init_from(self, out);
        });
    }

#undef M
#undef CM
#undef AM
#undef ACM
#define M(cls, sel, ...) objc::register_method(cls, sel, ::machlator::x86::host_fn(__VA_ARGS__))
#define CM(cls, sel, ...) objc::register_class_method(cls, sel, ::machlator::x86::host_fn(__VA_ARGS__))
#define AM(cls, sel, ...) add_method(cls, sel, ::machlator::x86::host_fn(__VA_ARGS__))
#define ACM(cls, sel, ...) add_class_method(cls, sel, ::machlator::x86::host_fn(__VA_ARGS__))
    // --- NSFileManager -------------------------------------------------------------------------------------------
    {
        ObjcClass* fm = g_cls_nsfilemanager;
        static bool (*const fail)(void**, int, bool, const std::string&) = +[](void** error, int e, bool writing, const std::string& what) {
            MLR_LOGW(kTag, "NSFileManager: %s: %s", what.c_str(), std::strerror(e));
            set_cocoa_error(error, cocoa_code(e, writing), what + ": " + std::strerror(e));
            return false;
        };
        static bool (*const copy_item)(void*, void*, void**) = +[](void* from, void* to, void** error) -> bool {
            if (error) *error = nullptr;
            const std::string src = host_of(from), dst = host_of(to);
            if (host_exists(dst)) return fail(error, EEXIST, true, "copy to " + host_path(to));
            if (!host_exists(src)) return fail(error, ENOENT, false, "copy of " + host_path(from));
            if (copy_tree_host(src, dst)) return true;
            const int e = errno;
            remove_tree_host(dst);
            return fail(error, e, true, "copy of " + host_path(from) + " to " + host_path(to));
        };
        static bool (*const move_item)(void*, void*, void**) = +[](void* from, void* to, void** error) -> bool {
            if (error) *error = nullptr;
            const std::string src = host_of(from), dst = host_of(to);
            if (host_exists(dst)) return fail(error, EEXIST, true, "move to " + host_path(to));
            if (move_host(src, dst)) return true;
            return fail(error, errno, true, "move of " + host_path(from) + " to " + host_path(to));
        };
        AM(fm, "copyItemAtPath:toPath:error:", +[](void*, SEL, void* a, void* b, void** e) -> bool { return copy_item(a, b, e); });
        AM(fm, "moveItemAtPath:toPath:error:", +[](void*, SEL, void* a, void* b, void** e) -> bool { return move_item(a, b, e); });
        AM(fm, "moveItemAtURL:toURL:error:", +[](void*, SEL, void* a, void* b, void** e) -> bool { return move_item(a, b, e); });
        AM(fm, "linkItemAtPath:toPath:error:", +[](void*, SEL, void* a, void* b, void** e) -> bool { return copy_item(a, b, e); });
        // The new item takes the original's place; the original is kept under the backup name while that happens and
        // removed after, unless NSFileManagerItemReplacementWithoutDeletingBackupItem (2).
        AM(fm, "replaceItemAtURL:withItemAtURL:backupItemName:options:resultingItemURL:error:",
           +[](void*, SEL, void* original, void* item, void* backup_name, uint64_t opts, void** result, void** error) -> bool {
               if (error) *error = nullptr;
               if (result) *result = nullptr;
               const std::string orig = host_of(original), next = host_of(item);
               const std::string backup = join(parent_of(orig), backup_name ? cf_string_utf8(backup_name) : "." + std::to_string(::getpid()) + ".mlr_replaced");
               if (!host_exists(next)) return fail(error, ENOENT, false, "replace with " + host_path(item));
               const bool had = host_exists(orig);
               if (had) {
                   remove_tree_host(backup);
                   if (!move_host(orig, backup)) return fail(error, errno, true, "backup of " + host_path(original));
               }
               if (!move_host(next, orig)) {
                   const int e = errno;
                   if (had) move_host(backup, orig);
                   return fail(error, e, true, "replace " + host_path(original));
               }
               if (had && !(backup_name && (opts & 2))) remove_tree_host(backup);
               MLR_LOGI(kTag, "NSFileManager: %s replaced by %s", host_path(original).c_str(), host_path(item).c_str());
               if (result) *result = original;
               return true;
           });
        AM(fm, "createDirectoryAtURL:withIntermediateDirectories:attributes:error:", +[](void* self, SEL, void* url, bool inter, void* attrs, void** e) -> bool {
            return fw_msg<bool>(self, "createDirectoryAtPath:withIntermediateDirectories:attributes:error:", url, inter, attrs, e);
        });
        AM(fm, "contentsOfDirectoryAtURL:includingPropertiesForKeys:options:error:", +[](void*, SEL, void* url, void*, uint64_t opts, void** error) -> void* {
            if (error) *error = nullptr;
            const std::string dir = host_path(url);
            DIR* d = ::opendir(host_of(url).c_str());
            if (!d) {
                fail(error, errno, false, "list " + dir);
                return nullptr;
            }
            std::vector<std::string> names;
            while (const dirent* e = ::readdir(d)) {
                const std::string n = e->d_name;
                if (n == "." || n == ".." || ((opts & 4) && n[0] == '.')) continue;  // NSDirectoryEnumerationSkipsHiddenFiles
                names.push_back(n);
            }
            ::closedir(d);
            std::sort(names.begin(), names.end());
            auto* r = new_owning_array();
            for (const std::string& n : names) {
                void* u = nsurl_fileURLWithPath(g_cls_nsurl, nullptr, make_nsstring(join(dir, n)));
                arr_insert(r, r->items.size(), u);
                release_any(u);
            }
            return objc::autorelease_object(r);
        });
        AM(fm, "enumeratorAtPath:", +[](void*, SEL, void* path) -> void* {
            std::vector<std::string> rel;
            const std::string host = host_of(path);
            struct stat st{};
            if (::stat(host.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return nullptr;
            list_tree(host, "", &rel);
            auto* r = new_owning_array();
            for (const std::string& p : rel) {
                void* t = make_nsstring(p);
                arr_insert(r, r->items.size(), t);
                release_any(t);
            }
            return new_enumerator(r, g_cls_dir_enum, host);
        });
        AM(fm, "enumeratorAtURL:includingPropertiesForKeys:options:errorHandler:", +[](void*, SEL, void* url, void*, uint64_t opts, void*) -> void* {
            std::vector<std::string> rel;
            const std::string host = host_of(url), dir = host_path(url);
            list_tree(host, "", &rel);
            auto* r = new_owning_array();
            for (const std::string& p : rel) {
                if ((opts & 4) && (p[0] == '.' || p.find("/.") != std::string::npos)) continue;  // hidden files
                if ((opts & 1) && p.find('/') != std::string::npos) continue;  // NSDirectoryEnumerationSkipsSubdirectoryDescendants
                void* u = nsurl_fileURLWithPath(g_cls_nsurl, nullptr, make_nsstring(join(dir, p)));
                arr_insert(r, r->items.size(), u);
                release_any(u);
            }
            auto* e = static_cast<OwningEnumObj*>(new_enumerator(r, g_cls_dir_enum));
            const std::string top = join(dir, "");  // the URLs' paths start with it
            e->above = static_cast<uint64_t>(std::count(top.begin(), top.end(), '/'));
            return e;
        });
        AM(fm, "stringWithFileSystemRepresentation:length:", +[](void*, SEL, const char* t, uint64_t n) -> void* {
            return objc::autorelease_object(make_nsstring(t ? std::string(t, n) : std::string()));
        });
        for (const char* sel : {"subpathsAtPath:", "subpathsOfDirectoryAtPath:error:"}) {
            AM(fm, sel, +[](void*, SEL, void* path, void** error) -> void* {
                std::vector<std::string> rel;
                const std::string host = host_of(path);
                struct stat st{};
                if (::stat(host.c_str(), &st) != 0) {
                    if (error) fail(error, errno, false, "list " + host_path(path));
                    return nullptr;
                }
                list_tree(host, "", &rel);
                auto* r = new_owning_array();
                for (const std::string& p : rel) {
                    void* t = make_nsstring(p);
                    arr_insert(r, r->items.size(), t);
                    release_any(t);
                }
                return objc::autorelease_object(r);
            });
        }
        AM(fm, "homeDirectoryForCurrentUser", +[](void*, SEL) -> void* {
            const char* h = std::getenv("HOME");
            return objc::autorelease_object(static_cast<ObjcObject*>(nsurl_fileURLWithPath(g_cls_nsurl, nullptr, make_nsstring(h ? h : "/"))));
        });
        AM(fm, "temporaryDirectory", +[](void*, SEL) -> void* {
            void* t = foundation_temp_dir();
            make_dirs(cf_string_utf8(t), true);
            return objc::autorelease_object(static_cast<ObjcObject*>(nsurl_fileURLWithPath(g_cls_nsurl, nullptr, t)));
        });
        AM(fm, "createFileAtPath:contents:attributes:", MLR_READING_CONTAINERS(+[](void*, SEL, void* path, CFDataObj* data, void*) -> bool {
            objc::vouch_unkept(data);
            const bool ok = write_location(path, data ? data->bytes.data() : nullptr, data ? data->bytes.size() : 0, true, nullptr);
            if (!ok) MLR_LOGW(kTag, "-[NSFileManager createFileAtPath:'%s'] failed", host_path(path).c_str());
            return ok;
        }));
        AM(fm, "contentsAtPath:", +[](void*, SEL, void* path) -> void* {
            std::vector<uint8_t> bytes;
            if (!read_location(path, &bytes, nullptr)) return nullptr;
            return objc::autorelease_object(new_data(bytes.data(), bytes.size()));
        });
        AM(fm, "attributesOfItemAtPath:error:", +[](void*, SEL, void* path, void** error) -> void* {
            if (error) *error = nullptr;
            void* a = file_attributes(host_of(path));
            if (!a) fail(error, errno, false, "attributes of " + host_path(path));
            return a;
        });
        AM(fm, "setAttributes:ofItemAtPath:error:", MLR_READING_CONTAINERS(+[](void*, SEL, CFDictObj* attrs, void* path, void** error) -> bool {
            if (error) *error = nullptr;
            if (!attrs || cf_kind_of(attrs) != CfKind::kDictionary) return true;
            const auto it = attrs->kv.find("NSFilePosixPermissions");
            if (it != attrs->kv.end() && ::chmod(host_of(path).c_str(), static_cast<mode_t>(number_as_int(it->second) & 07777)) != 0) {
                return fail(error, errno, true, "permissions of " + host_path(path));
            }
            return true;  // dates and owners stay as they are
        }));
        AM(fm, "createSymbolicLinkAtPath:withDestinationPath:error:", +[](void*, SEL, void* path, void* target, void** error) -> bool {
            if (error) *error = nullptr;
            const std::string at = host_of(path);
            darwin::note_host_path_changed(at);
            if (::symlink(cf_string_utf8(target).c_str(), at.c_str()) == 0) return true;
            return fail(error, errno, true, "link " + host_path(path));
        });
        AM(fm, "createSymbolicLinkAtURL:withDestinationURL:error:", +[](void* self, SEL, void* url, void* target, void** error) -> bool {
            return fw_msg<bool>(self, "createSymbolicLinkAtPath:withDestinationPath:error:", url, target, error);
        });
        AM(fm, "destinationOfSymbolicLinkAtPath:error:", +[](void*, SEL, void* path, void** error) -> void* {
            if (error) *error = nullptr;
            char buf[4096];
            const ssize_t n = ::readlink(host_of(path).c_str(), buf, sizeof(buf) - 1);
            if (n < 0) {
                fail(error, errno, false, "link " + host_path(path));
                return nullptr;
            }
            return new_text(std::string(buf, static_cast<size_t>(n)));
        });
        AM(fm, "isDeletableFileAtPath:", +[](void*, SEL, void* path) -> bool {
            return ::access(parent_of(host_of(path)).c_str(), W_OK) == 0;
        });
        AM(fm, "displayNameAtPath:", +[](void*, SEL, void* path) -> void* {
            std::string t = host_path(path);
            while (t.size() > 1 && t.back() == '/') t.pop_back();
            t = t.substr(t.rfind('/') + 1);
            if (t.size() > 4 && t.compare(t.size() - 4, 4, ".app") == 0) t.resize(t.size() - 4);
            return new_text(t);
        });
        // There is no Trash: the item goes.
        AM(fm, "trashItemAtURL:resultingItemURL:error:", +[](void*, SEL, void* url, void** result, void** error) -> bool {
            if (result) *result = nullptr;
            if (error) *error = nullptr;
            MLR_LOGI(kTag, "-[NSFileManager trashItemAtURL:'%s']: no Trash here, removed", host_path(url).c_str());
            if (remove_tree_host(host_of(url))) return true;
            return fail(error, errno, true, "remove " + host_path(url));
        });
        AM(fm, "contentsEqualAtPath:andPath:", +[](void*, SEL, void* a, void* b) -> bool {
            std::vector<uint8_t> x, y;
            return read_location(a, &x, nullptr) && read_location(b, &y, nullptr) && x == y;
        });
    }

    // --- NSURL ---------------------------------------------------------------------------------------------------
    {
        // Security-scoped access and bookmarks: every file the game can name is open to it here; a bookmark holds the path.
        for (ObjcClass* c : {g_cls_nsurl, g_cls_nsstring}) {
            AM(c, "startAccessingSecurityScopedResource", +[](void*, SEL) -> bool { return true; });
            AM(c, "stopAccessingSecurityScopedResource", +[](void*, SEL) {});
            AM(c, "bookmarkDataWithOptions:includingResourceValuesForKeys:relativeToURL:error:", +[](void* self, SEL, uint64_t, void*, void*, void** error) -> void* {
                if (error) *error = nullptr;
                const std::string t = "mlr-bookmark:" + host_path(self);
                return objc::autorelease_object(new_data(reinterpret_cast<const uint8_t*>(t.data()), t.size()));
            });
            AM(c, "resourceValuesForKeys:error:", MLR_READING_CONTAINERS(+[](void* self, SEL, CFArrayObj* keys, void** error) -> void* {
                auto* r = static_cast<CFDictObj*>(make_owning_dict(new_dict()));
                for (void* k : keys ? keys->items : std::vector<void*>()) {
                    void* v = nullptr;
                    if (fw_msg<bool>(self, "getResourceValue:forKey:error:", &v, k, error) && v) dict_put(r, object_key(r->kv, k), v, k);
                }
                return objc::autorelease_object(r);
            }));
            AM(c, "setResourceValue:forKey:error:", +[](void*, SEL, void*, void*, void** error) -> bool {
                if (error) *error = nullptr;
                return true;
            });
        }
        ACM(g_cls_nsurl, "URLByResolvingBookmarkData:options:relativeToURL:bookmarkDataIsStale:error:", MLR_READING_CONTAINERS(
            +[](ObjcClass*, SEL, CFDataObj* data, uint64_t, void*, bool* stale, void** error) -> void* {
                if (stale) *stale = false;
                const std::string t = data ? std::string(data->bytes.begin(), data->bytes.end()) : std::string();
                if (t.rfind("mlr-bookmark:", 0) != 0) {
                    set_cocoa_error(error, 259, "The bookmark could not be resolved.");
                    return nullptr;
                }
                return objc::autorelease_object(static_cast<ObjcObject*>(nsurl_fileURLWithPath(g_cls_nsurl, nullptr, make_nsstring(t.substr(13)))));
            }));
        ACM(g_cls_nsurl, "fileURLWithPathComponents:", +[](ObjcClass*, SEL, void* parts) -> void* {
            return objc::autorelease_object(static_cast<ObjcObject*>(nsurl_fileURLWithPath(
                g_cls_nsurl, nullptr, fw_msg(g_cls_nsstring, "pathWithComponents:", parts))));
        });
        AM(g_cls_nsurl, "initFileURLWithPath:", +[](void* self, SEL, void* p) -> void* {
            release_any(self);
            return nsurl_fileURLWithPath(g_cls_nsurl, nullptr, p);
        });
        AM(g_cls_nsurl, "initFileURLWithPath:isDirectory:", +[](void* self, SEL, void* p, bool) -> void* {
            release_any(self);
            return nsurl_fileURLWithPath(g_cls_nsurl, nullptr, p);
        });
        AM(g_cls_nsurl, "initWithString:", +[](void* self, SEL, void* s) -> void* {
            release_any(self);
            return retain_any(fw_msg(g_cls_nsurl, "URLWithString:", s));
        });
        // An address read against another one (RFC 3986, 5.2, without the "." and ".." of a path, which opening it resolves).
        // Sniper Elite 4 makes the names of its files so (issue 137). A file URL is a path here, and one that names a folder
        // has no "/" at its end, so what stands there on the drive decides.
        static std::string (*const against)(std::string, const void*, bool) = +[](std::string t, const void* base, bool coded) -> std::string {
            const std::string b = base ? cf_string_utf8(base) : std::string();
            if (b.empty() || (coded && (t.find("://") != std::string::npos || t.rfind("file:", 0) == 0))) return t;
            const size_t scheme = b.find("://");
            if (scheme == std::string::npos) {
                if (coded) {
                    if (void* plain = fw_msg(make_nsstring(t), "stringByRemovingPercentEncoding")) t = cf_string_utf8(plain);
                }
                if (t.empty() || t[0] == '/') return t.empty() ? b : t;
                struct stat st {};
                if (b.back() == '/') return b + t;
                if (::stat(b.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) return b + "/" + t;
                const size_t cut = b.rfind('/');
                return cut == std::string::npos ? t : b.substr(0, cut + 1) + t;
            }
            if (t.empty()) return b.substr(0, b.find('#'));
            if (t.rfind("//", 0) == 0) return b.substr(0, scheme + 1) + t;
            const size_t path = std::min(b.find_first_of("/?#", scheme + 3), b.size());
            if (t[0] == '/') return b.substr(0, path) + t;
            const size_t end = std::min(b.find_first_of(t[0] == '#' ? "#" : "?#", path), b.size());
            if (t[0] == '?' || t[0] == '#') return b.substr(0, end) + t;
            const size_t cut = end > path ? b.rfind('/', end - 1) : std::string::npos;
            return (cut == std::string::npos || cut < path ? b.substr(0, path) + "/" : b.substr(0, cut + 1)) + t;
        };
        ACM(g_cls_nsurl, "URLWithString:relativeToURL:", +[](ObjcClass*, SEL, void* s, void* base) -> void* {
            return s ? objc::autorelease_object(static_cast<ObjcObject*>(fw_msg(g_cls_nsurl, "URLWithString:", make_nsstring(against(cf_string_utf8(s), base, true)))))
                     : nullptr;
        });
        AM(g_cls_nsurl, "initWithString:relativeToURL:", +[](void* self, SEL, void* s, void* base) -> void* {
            release_any(self);
            return s ? fw_msg(g_cls_nsurl, "URLWithString:", make_nsstring(against(cf_string_utf8(s), base, true))) : nullptr;
        });
        ACM(g_cls_nsurl, "fileURLWithPath:relativeToURL:", +[](ObjcClass*, SEL, void* p, void* base) -> void* {
            return p ? objc::autorelease_object(static_cast<ObjcObject*>(nsurl_fileURLWithPath(
                           g_cls_nsurl, nullptr, make_nsstring(against(cf_string_utf8(p), base, false))))) : nullptr;
        });
        ACM(g_cls_nsurl, "fileURLWithPath:isDirectory:relativeToURL:", +[](ObjcClass*, SEL, void* p, bool, void* base) -> void* {
            return fw_msg(g_cls_nsurl, "fileURLWithPath:relativeToURL:", p, base);
        });
        AM(g_cls_nsurl, "initFileURLWithPath:relativeToURL:", +[](void* self, SEL, void* p, void* base) -> void* {
            release_any(self);
            return p ? nsurl_fileURLWithPath(g_cls_nsurl, nullptr, make_nsstring(against(cf_string_utf8(p), base, false))) : nullptr;
        });
        AM(g_cls_nsurl, "initFileURLWithPath:isDirectory:relativeToURL:", +[](void* self, SEL, void* p, bool, void* base) -> void* {
            return fw_msg(self, "initFileURLWithPath:relativeToURL:", p, base);
        });
        // The parts of a web address (an NSURL of +URLWithString:; file URLs are paths).
        static std::string (*const url_part)(const void*, int) = +[](const void* self, int part) -> std::string {
            const std::string t = cf_string_utf8(self);
            const size_t scheme = t.find("://");
            if (scheme == std::string::npos) return {};
            const size_t auth = scheme + 3, path = t.find_first_of("/?#", auth);
            std::string authority = t.substr(auth, path == std::string::npos ? std::string::npos : path - auth);
            if (const size_t at = authority.rfind('@'); at != std::string::npos) authority.erase(0, at + 1);
            const size_t q = t.find('?', auth), f = t.find('#', auth);
            switch (part) {
                case 0: {  // host
                    if (!authority.empty() && authority[0] == '[') return authority.substr(1, authority.find(']') - 1);
                    return authority.substr(0, authority.rfind(':') == std::string::npos ? std::string::npos : authority.rfind(':'));
                }
                case 1: {  // port
                    const size_t colon = authority.rfind(':');
                    return colon == std::string::npos || authority.find(']', colon) != std::string::npos ? std::string() : authority.substr(colon + 1);
                }
                case 2: return q == std::string::npos ? std::string() : t.substr(q + 1, f == std::string::npos || f < q ? std::string::npos : f - q - 1);
                case 3: return f == std::string::npos ? std::string() : t.substr(f + 1);
                default: {  // path
                    if (path == std::string::npos || t[path] != '/') return "/";
                    const size_t end = t.find_first_of("?#", path);
                    return t.substr(path, end == std::string::npos ? std::string::npos : end - path);
                }
            }
        };
        AM(g_cls_nsurl, "host", +[](void* self, SEL) -> void* {
            const std::string h = url_part(self, 0);
            return h.empty() ? nullptr : new_text(h);
        });
        AM(g_cls_nsurl, "port", +[](void* self, SEL) -> void* {
            const std::string p = url_part(self, 1);
            return p.empty() ? nullptr : objc::autorelease_object(new_number(std::atoll(p.c_str()), std::atof(p.c_str()), false));
        });
        AM(g_cls_nsurl, "query", +[](void* self, SEL) -> void* {
            const std::string q = url_part(self, 2);
            return q.empty() ? nullptr : new_text(q);
        });
        AM(g_cls_nsurl, "fragment", +[](void* self, SEL) -> void* {
            const std::string f = url_part(self, 3);
            return f.empty() ? nullptr : new_text(f);
        });
        AM(g_cls_nsurl, "lastPathComponent", +[](void* self, SEL) -> void* {
            std::string p = cf_string_utf8(self).find("://") == std::string::npos ? cf_string_utf8(self) : url_part(self, 4);
            while (p.size() > 1 && p.back() == '/') p.pop_back();
            return new_text(p == "/" ? p : p.substr(p.rfind('/') + 1));
        });
        AM(g_cls_nsurl, "pathExtension", +[](void* self, SEL) -> void* {
            std::string p = cf_string_utf8(self).find("://") == std::string::npos ? cf_string_utf8(self) : url_part(self, 4);
            p = p.substr(p.rfind('/') + 1);
            const size_t dot = p.rfind('.');
            return new_text(dot == std::string::npos || dot == 0 ? std::string() : p.substr(dot + 1));
        });
        AM(g_cls_nsurl, "pathComponents", +[](void* self, SEL) -> void* {
            const std::string p = cf_string_utf8(self).find("://") == std::string::npos ? cf_string_utf8(self) : url_part(self, 4);
            auto* r = new_owning_array();
            const auto add = [&](const std::string& s) {
                void* t = make_nsstring(s);
                arr_insert(r, r->items.size(), t);
                release_any(t);
            };
            if (!p.empty() && p[0] == '/') add("/");
            for (size_t at = 0; at < p.size();) {
                const size_t end = std::min(p.find('/', at), p.size());
                if (end > at) add(p.substr(at, end - at));
                at = end + 1;
            }
            return objc::autorelease_object(r);
        });
        // In place of NSObject's own, which AM would leave there.
        const auto instead = [](const char* sel, auto fn) { objc::register_method(g_cls_nsurl, sel, ::machlator::x86::host_fn(fn)); };
        instead("isEqual:", +[](void* self, SEL, void* other) -> bool {
            return self == other || (other && (objc::object_class(other) == g_cls_nsurl || cf_is_string(other)) &&
                                     cf_string_utf8(self) == cf_string_utf8(other));
        });
        instead("hash", +[](void* self, SEL) -> uint64_t { return std::hash<std::string>()(cf_string_utf8(self)); });
        instead("description", +[](void* self, SEL) -> void* { return fw_msg(self, "absoluteString"); });
        AM(g_cls_nsurl, "fileSystemRepresentation", +[](void* self, SEL) -> const char* {
            void* path = fw_msg(self, "path");
            return path ? fw_msg<const char*>(path, "fileSystemRepresentation") : nullptr;
        });
        AM(g_cls_nsurl, "relativeString", +[](void* self, SEL) -> void* { return fw_msg(self, "absoluteString"); });
        AM(g_cls_nsurl, "baseURL", +[](void*, SEL) -> void* { return nullptr; });
    }

    // --- NSBundle ------------------------------------------------------------------------------------------------
    if (ObjcClass* b = objc::lookup_class("NSBundle")) {
        AM(b, "resourceURL", +[](void* self, SEL) -> void* {
            void* p = fw_msg(self, "resourcePath");
            return p ? objc::autorelease_object(static_cast<ObjcObject*>(nsurl_fileURLWithPath(g_cls_nsurl, nullptr, p))) : nullptr;
        });
        AM(b, "builtInPlugInsURL", +[](void* self, SEL) -> void* {
            void* p = fw_msg(self, "builtInPlugInsPath");
            return p ? objc::autorelease_object(static_cast<ObjcObject*>(nsurl_fileURLWithPath(g_cls_nsurl, nullptr, p))) : nullptr;
        });
        AM(b, "privateFrameworksPath", +[](void* self, SEL) -> void* { return new_text(cf_string_utf8(fw_msg(self, "bundlePath")) + "/Contents/Frameworks"); });
        AM(b, "privateFrameworksURL", +[](void* self, SEL) -> void* {
            return objc::autorelease_object(static_cast<ObjcObject*>(nsurl_fileURLWithPath(g_cls_nsurl, nullptr, fw_msg(self, "privateFrameworksPath"))));
        });
        AM(b, "sharedSupportPath", +[](void* self, SEL) -> void* { return new_text(cf_string_utf8(fw_msg(self, "bundlePath")) + "/Contents/SharedSupport"); });
        ACM(b, "bundleForClass:", +[](ObjcClass* c, SEL, void*) -> void* { return fw_msg(c, "mainBundle"); });
        ACM(b, "allBundles", +[](ObjcClass* c, SEL) -> void* {
            auto* r = new_owning_array();
            arr_insert(r, 0, fw_msg(c, "mainBundle"));
            return objc::autorelease_object(r);
        });
        AM(b, "developmentLocalization", +[](void*, SEL) -> void* { return new_text("en"); });
        for (const char* sel : {"preferredLocalizations", "localizations"}) {
            AM(b, sel, +[](void*, SEL) -> void* {
                auto* r = new_owning_array();
                void* t = make_nsstring("en");
                arr_insert(r, 0, t);
                release_any(t);
                return objc::autorelease_object(r);
            });
        }
        // The one of `list` the player's languages ask for first (the phone's language, MACHLATOR_LOCALE), else English,
        // else the first: one item, never none for a list that has some, as on macOS. Civilization VI sorts its languages
        // by calling it until its list is empty; with `localizations` above and this missing (nil) its start went round
        // that loop for good (test builds 0.4.x).
        static void* (*const s_preferred)(void*, void*) = +[](void* list, void* prefs) -> void* {
            auto* r = new_owning_array();
            const uint64_t n = list ? fw_msg<uint64_t>(list, "count") : 0;
            std::vector<std::pair<void*, std::string>> have;  // the item and its name, lower case, '-' for '_'
            for (uint64_t i = 0; i < n; ++i) {
                void* o = fw_msg(list, "objectAtIndex:", i);
                std::string s = cf_string_utf8(o);
                for (char& c : s) c = c == '_' ? '-' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                have.emplace_back(o, std::move(s));
            }
            if (have.empty()) return objc::autorelease_object(r);
            std::vector<std::string> wanted;
            const uint64_t np = prefs ? fw_msg<uint64_t>(prefs, "count") : 0;
            for (uint64_t i = 0; i < np; ++i) wanted.push_back(cf_string_utf8(fw_msg(prefs, "objectAtIndex:", i)));
            if (!prefs) wanted.push_back(darwin::system_locale().tag);
            wanted.push_back("en");
            // Old .lproj names of a language ("English.lproj").
            static const std::pair<const char*, const char*> kNames[] = {
                {"english", "en"}, {"french", "fr"}, {"german", "de"}, {"spanish", "es"}, {"italian", "it"}, {"japanese", "ja"},
                {"dutch", "nl"}, {"russian", "ru"}, {"polish", "pl"}, {"portuguese", "pt"}, {"korean", "ko"}, {"chinese", "zh"}};
            const auto language_of = [&](const std::string& s) {
                for (const auto& [name, code] : kNames) if (s == name) return std::string(code);
                return s.substr(0, s.find('-'));
            };
            void* pick = nullptr;
            for (std::string w : wanted) {
                for (char& c : w) c = c == '_' ? '-' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                for (const auto& [o, s] : have) {
                    if (s == w) {  // the language and region as asked
                        pick = o;
                        break;
                    }
                }
                if (!pick) {
                    for (const auto& [o, s] : have) {
                        if (language_of(s) == language_of(w)) {
                            pick = o;
                            break;
                        }
                    }
                }
                if (pick) break;
            }
            arr_insert(r, 0, pick ? pick : have.front().first);
            return objc::autorelease_object(r);
        };
        ACM(b, "preferredLocalizationsFromArray:", +[](ObjcClass*, SEL, void* list) -> void* { return s_preferred(list, nullptr); });
        ACM(b, "preferredLocalizationsFromArray:forPreferences:",
            +[](ObjcClass*, SEL, void* list, void* prefs) -> void* { return s_preferred(list, prefs); });
        AM(b, "URLForResource:withExtension:subdirectory:", +[](void* self, SEL, void* name, void* ext, void* sub) -> void* {
            void* p = fw_msg(self, "pathForResource:ofType:inDirectory:", name, ext, sub);
            return p ? objc::autorelease_object(static_cast<ObjcObject*>(nsurl_fileURLWithPath(g_cls_nsurl, nullptr, p))) : nullptr;
        });
        AM(b, "pathsForResourcesOfType:inDirectory:", +[](void* self, SEL, void* ext, void* sub) -> void* {
            std::string dir = cf_string_utf8(fw_msg(self, "resourcePath"));
            if (sub && !cf_string_utf8(sub).empty()) dir = join(dir, cf_string_utf8(sub));
            const std::string e = ext ? cf_string_utf8(ext) : std::string();
            auto* r = new_owning_array();
            if (DIR* d = ::opendir(darwin::remap_darwin_path(dir.c_str()).c_str())) {
                std::vector<std::string> names;
                while (const dirent* x = ::readdir(d)) {
                    const std::string n = x->d_name;
                    if (n == "." || n == "..") continue;
                    if (e.empty() || (n.size() > e.size() + 1 && n.compare(n.size() - e.size() - 1, std::string::npos, "." + e) == 0)) names.push_back(n);
                }
                ::closedir(d);
                std::sort(names.begin(), names.end());
                for (const std::string& n : names) {
                    void* t = make_nsstring(join(dir, n));
                    arr_insert(r, r->items.size(), t);
                    release_any(t);
                }
            }
            return objc::autorelease_object(r);
        });
    }

    // --- NSUserDefaults ------------------------------------------------------------------------------------------
    if (ObjcClass* ud = objc::lookup_class("NSUserDefaults")) {
        static void* (*const of_kind)(void*, void*, CfKind) = +[](void* self, void* key, CfKind kind) -> void* {
            void* v = fw_msg(self, "objectForKey:", key);
            return cf_kind_of(v) == kind ? v : nullptr;
        };
        AM(ud, "dataForKey:", +[](void* self, SEL, void* k) -> void* { return of_kind(self, k, CfKind::kData); });
        AM(ud, "arrayForKey:", +[](void* self, SEL, void* k) -> void* { return of_kind(self, k, CfKind::kArray); });
        AM(ud, "dictionaryForKey:", +[](void* self, SEL, void* k) -> void* { return of_kind(self, k, CfKind::kDictionary); });
        AM(ud, "stringArrayForKey:", +[](void* self, SEL, void* k) -> void* {
            void* const found = of_kind(self, k, CfKind::kArray);
            const Readable<CFArrayObj> a(found);
            if (!a) return nullptr;
            for (void* o : a->items) {
                if (!cf_is_string(o)) return nullptr;
            }
            return found;
        });
        AM(ud, "URLForKey:", +[](void* self, SEL, void* k) -> void* {
            void* v = fw_msg(self, "objectForKey:", k);
            if (!cf_is_string(v)) return nullptr;
            std::string t = cf_string_utf8(v);
            if (t.rfind("file://", 0) == 0) t.erase(0, 7);
            return objc::autorelease_object(static_cast<ObjcObject*>(nsurl_fileURLWithPath(g_cls_nsurl, nullptr, make_nsstring(t))));
        });
        AM(ud, "setURL:forKey:", +[](void* self, SEL, void* url, void* k) {
            fw_msg<void>(self, "setObject:forKey:", url ? fw_msg(url, "absoluteString") : nullptr, k);
        });
        AM(ud, "objectIsForcedForKey:", +[](void*, SEL, void*) -> bool { return false; });
        AM(ud, "addSuiteNamed:", +[](void*, SEL, void*) {});
        AM(ud, "removeSuiteNamed:", +[](void*, SEL, void*) {});
    }

    // --- NSStream / NSInputStream --------------------------------------------------------------------------------
    {
        ObjcClass* stream = cls_or_new("NSStream", nsobj);
        g_cls_input_stream = cls_or_new("NSInputStream", stream, sizeof(InputStreamObj));
        ObjcClass* in = g_cls_input_stream;
        objc::set_object_type<InputStreamObj>(in);
        static void* (*const file_stream)(InputStreamObj*, void*) = +[](InputStreamObj* s, void* where) -> void* {
            if (!s) return nullptr;
            const std::string t = host_path(where);
            if (is_web(t)) {
                read_location(where, &s->data, nullptr);  // a web address: read whole when made
            } else {
                s->path = host_of(where);
            }
            return s;
        };
        M(in, "initWithURL:", +[](InputStreamObj* self, SEL, void* url) -> void* { return file_stream(self, url); });
        M(in, "initWithFileAtPath:", +[](InputStreamObj* self, SEL, void* p) -> void* { return file_stream(self, p); });
        M(in, "initWithData:", MLR_READING_CONTAINERS(+[](InputStreamObj* self, SEL, CFDataObj* d) -> void* {
            objc::vouch_unkept(d);
            if (self && d) self->data = d->bytes;
            return self;
        }));
        for (const char* sel : {"inputStreamWithURL:", "inputStreamWithFileAtPath:"}) {
            CM(in, sel, +[](ObjcClass* c, SEL, void* where) -> void* {
                auto* s = objc::make_object<InputStreamObj>(c);
                return objc::autorelease_object(static_cast<ObjcObject*>(file_stream(s, where)));
            });
        }
        CM(in, "inputStreamWithData:", MLR_READING_CONTAINERS(+[](ObjcClass* c, SEL, CFDataObj* d) -> void* {
            objc::vouch_unkept(d);
            auto* s = objc::make_object<InputStreamObj>(c);
            if (d) s->data = d->bytes;
            return objc::autorelease_object(s);
        }));
        M(in, "open", +[](InputStreamObj* self, SEL) {
            if (!self || self->status != 0) return;
            if (!self->path.empty()) {
                vfs::ensure_file(self->path);
                self->fd = ::open(self->path.c_str(), O_RDONLY | O_CLOEXEC);
                if (self->fd < 0) {
                    self->error = errno;
                    self->status = 7;
                    MLR_LOGW(kTag, "NSInputStream: %s: %s", self->path.c_str(), std::strerror(errno));
                    return;
                }
            }
            self->status = 2;
        });
        M(in, "close", +[](InputStreamObj* self, SEL) {
            if (!self) return;
            if (self->fd >= 0) ::close(self->fd);
            self->fd = -1;
            self->status = 6;
        });
        M(in, "read:maxLength:", +[](InputStreamObj* self, SEL, uint8_t* buf, uint64_t max) -> int64_t {
            if (!self || !buf || (self->status != 2 && self->status != 5)) return -1;
            if (self->fd >= 0) {
                const auto most = static_cast<size_t>(std::min<uint64_t>(max, 1u << 30));
                const darwin::cold::KernelWrite kernel_write(buf, most);
                ssize_t n;
                do {
                    n = ::read(self->fd, buf, most);
                } while (n < 0 && errno == EINTR);
                if (n < 0) {
                    self->error = errno;
                    self->status = 7;
                    return -1;
                }
                if (n == 0) self->status = 5;
                return n;
            }
            const size_t n = static_cast<size_t>(std::min<uint64_t>(max, self->data.size() - self->pos));
            std::memcpy(buf, self->data.data() + self->pos, n);
            self->pos += n;
            if (n == 0) self->status = 5;
            return static_cast<int64_t>(n);
        });
        M(in, "getBuffer:length:", +[](InputStreamObj*, SEL, void*, void*) -> bool { return false; });
        M(in, "hasBytesAvailable", +[](InputStreamObj* self, SEL) -> bool {
            if (!self || self->status != 2) return false;
            return self->fd >= 0 || self->pos < self->data.size();
        });
        M(in, "streamStatus", +[](InputStreamObj* self, SEL) -> int64_t { return self ? self->status : 0; });
        M(in, "streamError", +[](InputStreamObj* self, SEL) -> void* {
            if (!self || !self->error) return nullptr;
            void* e = nullptr;
            set_error_out(&e, self->error, "stream " + self->path);
            return objc::autorelease_object(static_cast<ObjcObject*>(e));
        });
        M(in, "delegate", +[](InputStreamObj* self, SEL) -> void* { return self ? self->delegate : nullptr; });
        M(in, "setDelegate:", +[](InputStreamObj* self, SEL, void* d) {
            if (self) self->delegate = d;
        });
        M(in, "propertyForKey:", +[](InputStreamObj*, SEL, void*) -> void* { return nullptr; });
        M(in, "setProperty:forKey:", +[](InputStreamObj*, SEL, void*, void*) -> bool { return false; });
        for (const char* sel : {"scheduleInRunLoop:forMode:", "removeFromRunLoop:forMode:"}) {
            M(in, sel, +[](InputStreamObj*, SEL, void*, void*) {});
        }
    }

    // --- NSURLSession --------------------------------------------------------------------------------------------
    {
        ObjcClass* config = cls_or_new("NSURLSessionConfiguration", nsobj);
        for (const char* sel : {"defaultSessionConfiguration", "ephemeralSessionConfiguration"}) {
            ACM(config, sel, +[](ObjcClass* c, SEL) -> void* { return objc::autorelease_object(objc::alloc_object(c, sizeof(ObjcObject))); });
        }
        ACM(config, "backgroundSessionConfigurationWithIdentifier:", +[](ObjcClass* c, SEL, void*) -> void* {
            return objc::autorelease_object(objc::alloc_object(c, sizeof(ObjcObject)));
        });
        for (const char* sel : {"setTimeoutIntervalForRequest:", "setTimeoutIntervalForResource:"}) AM(config, sel, +[](void*, SEL, double) {});
        for (const char* sel : {"setRequestCachePolicy:", "setHTTPMaximumConnectionsPerHost:", "setAllowsCellularAccess:", "setWaitsForConnectivity:",
                                "setHTTPShouldSetCookies:", "setHTTPCookieAcceptPolicy:", "setDiscretionary:", "setNetworkServiceType:"}) {
            AM(config, sel, +[](void*, SEL, uint64_t) {});
        }
        for (const char* sel : {"setHTTPAdditionalHeaders:", "setURLCache:", "setHTTPCookieStorage:", "setURLCredentialStorage:", "setProtocolClasses:",
                                "setConnectionProxyDictionary:"}) {
            AM(config, sel, +[](void*, SEL, void*) {});
        }
        g_cls_url_session = cls_or_new("NSURLSession", nsobj, sizeof(UrlSessionObj));
        ObjcClass* session = g_cls_url_session;
        ObjcClass* task = cls_or_new("NSURLSessionTask", nsobj, sizeof(UrlTaskObj));
        g_cls_url_task = cls_or_new("NSURLSessionDataTask", task, sizeof(UrlTaskObj));
        g_cls_url_download_task = cls_or_new("NSURLSessionDownloadTask", task, sizeof(UrlTaskObj));
        static UrlSessionObj* (*const new_session)(ObjcClass*, void*, void*) = +[](ObjcClass* c, void* cfg, void* delegate) {
            auto* s = objc::make_object<UrlSessionObj>(c);  // ~UrlSessionObj releases both
            s->configuration = retain_any(cfg);
            s->delegate = retain_any(delegate);
            return s;
        };
        ACM(session, "sharedSession", +[](ObjcClass* c, SEL) -> void* {
            static UrlSessionObj* const s_shared = [](ObjcClass* cls) {
                UrlSessionObj* s = new_session(cls, nullptr, nullptr);
                s->shared = true;
                return s;
            }(c);
            return s_shared;
        });
        ACM(session, "sessionWithConfiguration:", +[](ObjcClass* c, SEL, void* cfg) -> void* {
            return objc::autorelease_object(static_cast<ObjcObject*>(new_session(c, cfg, nullptr)));
        });
        ACM(session, "sessionWithConfiguration:delegate:delegateQueue:", +[](ObjcClass* c, SEL, void* cfg, void* delegate, void*) -> void* {
            return objc::autorelease_object(static_cast<ObjcObject*>(new_session(c, cfg, delegate)));
        });
        AM(session, "configuration", +[](UrlSessionObj* s, SEL) -> void* { return s ? s->configuration : nullptr; });
        AM(session, "delegate", +[](UrlSessionObj* s, SEL) -> void* { return s ? s->delegate : nullptr; });
        AM(session, "finishTasksAndInvalidate", +[](UrlSessionObj* s, SEL) { invalidate_url_session(s, false); });
        AM(session, "invalidateAndCancel", +[](UrlSessionObj* s, SEL) { invalidate_url_session(s, true); });
        AM(session, "dataTaskWithRequest:completionHandler:", +[](UrlSessionObj* s, SEL, void* req, void* blk) -> void* { return new_url_task(s, req, blk, false); });
        AM(session, "dataTaskWithRequest:", +[](UrlSessionObj* s, SEL, void* req) -> void* { return new_url_task(s, req, nullptr, false); });
        AM(session, "dataTaskWithURL:completionHandler:", +[](UrlSessionObj* s, SEL, void* url, void* blk) -> void* {
            return new_url_task(s, request_for(url), blk, false);
        });
        AM(session, "dataTaskWithURL:", +[](UrlSessionObj* s, SEL, void* url) -> void* { return new_url_task(s, request_for(url), nullptr, false); });
        AM(session, "downloadTaskWithRequest:completionHandler:", +[](UrlSessionObj* s, SEL, void* req, void* blk) -> void* { return new_url_task(s, req, blk, true); });
        AM(session, "downloadTaskWithURL:completionHandler:", +[](UrlSessionObj* s, SEL, void* url, void* blk) -> void* {
            return new_url_task(s, request_for(url), blk, true);
        });
        AM(session, "uploadTaskWithRequest:fromData:completionHandler:",
           +[](UrlSessionObj* s, SEL, void* req, void* data, void* blk) -> void* {
               void* copy = req ? fw_msg(req, "mutableCopy") : nullptr;
               if (copy && data) fw_msg<void>(copy, "setHTTPBody:", data);
               void* task_obj = new_url_task(s, copy ? copy : req, blk, false);
               if (copy) release_any(copy);
               return task_obj;
           });
        M(task, "resume", +[](UrlTaskObj* t, SEL) {
            if (!t || !url_task_resume_state(t->state)) return;
            start_url_task(t);
        });
        M(task, "cancel", +[](UrlTaskObj* t, SEL) {
            if (!t) return;
            if (url_task_cancel_state(t->state) == UrlTaskCancel::kUnstarted) start_url_task(t);
        });
        M(task, "suspend", +[](UrlTaskObj*, SEL) {});
        M(task, "state", +[](UrlTaskObj* t, SEL) -> int64_t { return t ? t->state.load() : 3; });
        for (const char* sel : {"originalRequest", "currentRequest"}) {
            M(task, sel, +[](UrlTaskObj* t, SEL) -> void* { return t ? t->request : nullptr; });
        }
        M(task, "response", +[](UrlTaskObj* t, SEL) -> void* { return t ? t->response : nullptr; });
        M(task, "error", +[](UrlTaskObj* t, SEL) -> void* { return t ? t->error : nullptr; });
        M(task, "delegate", +[](UrlTaskObj* t, SEL) -> void* { return t ? t->delegate : nullptr; });
        M(task, "setDelegate:", +[](UrlTaskObj* t, SEL, void* d) {
            if (!t || t->delegate == d) return;
            release_any(t->delegate);
            t->delegate = retain_any(d);
        });
        M(task, "taskIdentifier", +[](UrlTaskObj* t, SEL) -> uint64_t { return t ? t->id : 0; });
        M(task, "countOfBytesReceived", +[](UrlTaskObj* t, SEL) -> int64_t { return t ? t->received.load() : 0; });
        M(task, "countOfBytesExpectedToReceive", +[](UrlTaskObj* t, SEL) -> int64_t { return t ? t->expected.load() : -1; });
        M(task, "setPriority:", +[](UrlTaskObj*, SEL, float) {});
        M(task, "setTaskDescription:", +[](UrlTaskObj*, SEL, void*) {});
        M(task, "progress", +[](UrlTaskObj*, SEL) -> void* { return nullptr; });
    }

#undef M
#undef CM
#undef AM
#undef ACM
    for (ObjcClass* c : {g_cls_nsstring, g_cls_nsdata, g_cls_nsarray, g_cls_nsdict, g_cls_nsset, g_cls_nsnumber, g_cls_nsurl,
                         objc::lookup_class("NSDate"), objc::lookup_class("NSValue")}) {
        objc::add_protocols(c, {"NSCopying", "NSCoding", "NSSecureCoding"});
    }
    register_invocation(nsobj, resolver);
    for (ObjcClass* c : {g_cls_nsstring, g_cls_nsdata, g_cls_nsarray, g_cls_nsdict, g_cls_nsset}) {
        objc::add_protocols(c, {"NSMutableCopying"});
    }
    for (ObjcClass* c : {g_cls_nsarray, g_cls_nsdict, g_cls_nsset}) objc::add_protocols(c, {"NSFastEnumeration"});
    MLR_LOGI(kTag, "Foundation additions registered (NSSet, block enumeration, NSString / NSData / NSFileManager / NSURL files, "
             "block timers and threads, performs, NSInputStream, NSURLSession)");
}

}  // namespace
