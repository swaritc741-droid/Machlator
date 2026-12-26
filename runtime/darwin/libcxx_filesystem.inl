// Part of libcxx_bridge.cpp: the std::filesystem operations beyond the ones games were first seen to use. Included there,
// inside namespace machlator::darwin and its anonymous namespace, after DarwinDirStream.
//
// An operation nobody provides is a stub that answers 0: std::filesystem::rename then does nothing and reports nothing, so
// a game that writes a file under a temporary name and renames it never gets it. The enums (perms, perm_options,
// copy_options, directory_options) and file_time_type are the same in Apple's and the NDK's libc++.
//
// remove, rename and create_directory go through the C calls of the game (darwin_errno_fs.cpp), which map the path, keep
// the folder tables right and know the overlay of a game run from a PC. They leave the host's errno.

std::error_code last_host_error() { return {errno, std::generic_category()}; }

bool d_fs_remove(const DarwinPath* p, DarwinErrorCode* ec) {
    std::error_code lec;
    int r = darwin_unlink(p->pn.data());
    if (r != 0 && errno == EISDIR) r = darwin_rmdir(p->pn.data());
    if (r != 0 && errno != ENOENT) lec = last_host_error();
    fs_write_ec(ec, lec, "remove", p);
    return r == 0;
}

uint64_t d_fs_remove_all(const DarwinPath* p, DarwinErrorCode* ec) {
    std::error_code lec;
    const std::filesystem::path host = dpath_to_host(p);
    const uint64_t n = std::filesystem::remove_all(host, lec);
    if (n != 0) note_host_path_changed(host.string(), true);  // after an error too: some of it may be gone
    fs_write_ec(ec, lec, "remove_all", p);
    return n;
}

void d_fs_rename(const DarwinPath* from, const DarwinPath* to, DarwinErrorCode* ec) {
    std::error_code lec;
    if (darwin_rename(from->pn.data(), to->pn.data()) != 0) lec = last_host_error();
    fs_write_ec(ec, lec, "rename", from, to);
}

// Makes the folder; one that is there already is no error, and no new folder.
bool make_directory(const DarwinPath* p, mode_t mode, std::error_code& lec) {
    if (darwin_mkdir(p->pn.data(), mode) == 0) return true;
    const std::error_code why = last_host_error();
    std::error_code ignored;
    if (why.value() != EEXIST || !std::filesystem::is_directory(dpath_to_host(p), ignored)) lec = why;
    return false;
}
bool d_fs_create_directory(const DarwinPath* p, DarwinErrorCode* ec) {
    std::error_code lec;
    const bool ok = make_directory(p, 0777, lec);
    fs_write_ec(ec, lec, "create_directory", p);
    return ok;
}
bool d_fs_create_directory_like(const DarwinPath* p, const DarwinPath* like, DarwinErrorCode* ec) {
    std::error_code lec;
    const std::filesystem::file_status st = std::filesystem::status(dpath_to_host(like), lec);
    bool ok = false;
    if (!lec && !std::filesystem::is_directory(st)) lec = std::make_error_code(std::errc::not_a_directory);
    if (!lec) ok = make_directory(p, static_cast<mode_t>(st.permissions()), lec);
    fs_write_ec(ec, lec, "create_directory", p, like);
    return ok;
}

void d_fs_copy(const DarwinPath* from, const DarwinPath* to, unsigned opts, DarwinErrorCode* ec) {
    std::error_code lec;
    const std::filesystem::path dst = dpath_to_host(to);
    std::filesystem::copy(dpath_to_host(from), dst, static_cast<std::filesystem::copy_options>(opts), lec);
    note_host_path_changed(dst.string(), true);  // whole folders, and what was made before an error
    fs_write_ec(ec, lec, "copy", from, to);
}

void d_fs_resize_file(const DarwinPath* p, uint64_t size, DarwinErrorCode* ec) {
    std::error_code lec;
    const std::filesystem::path host = dpath_to_host(p);
    std::filesystem::resize_file(host, size, lec);
    if (!lec) note_host_path_changed(host.string());
    fs_write_ec(ec, lec, "resize_file", p);
}

void d_fs_permissions(const DarwinPath* p, unsigned perms, unsigned char opts, DarwinErrorCode* ec) {
    std::error_code lec;
    const std::filesystem::path host = dpath_to_host(p);
    std::filesystem::permissions(host, static_cast<std::filesystem::perms>(perms),
                                 static_cast<std::filesystem::perm_options>(opts), lec);
    if (!lec) note_host_path_changed(host.string());
    fs_write_ec(ec, lec, "permissions", p);
}

// The time is an __int128, and it comes as its two halves: Apple's arm64 calling convention passes one in the next two
// registers (x1, x2), the standard one starts at an even register (x2, x3) and would take the error_code for its upper half.
void d_fs_set_last_write_time(const DarwinPath* p, uint64_t lo, int64_t hi, DarwinErrorCode* ec) {
    using Time = std::filesystem::file_time_type;
    const Time t{Time::duration{static_cast<__int128>(static_cast<unsigned __int128>(hi) << 64 | lo)}};
    std::error_code lec;
    const std::filesystem::path host = dpath_to_host(p);
    std::filesystem::last_write_time(host, t, lec);
    if (!lec) note_host_path_changed(host.string());
    fs_write_ec(ec, lec, "last_write_time", p);
}

bool d_fs_is_empty(const DarwinPath* p, DarwinErrorCode* ec) {
    std::error_code lec;
    const bool r = std::filesystem::is_empty(dpath_to_host(p), lec);
    fs_write_ec(ec, lec, "is_empty", p);
    return r;
}

bool d_fs_equivalent(const DarwinPath* a, const DarwinPath* b, DarwinErrorCode* ec) {
    std::error_code lec;
    const bool r = std::filesystem::equivalent(dpath_to_host(a), dpath_to_host(b), lec);
    fs_write_ec(ec, lec, "equivalent", a, b);
    return r;
}

uint64_t d_fs_hard_link_count(const DarwinPath* p, DarwinErrorCode* ec) {
    std::error_code lec;
    const uint64_t n = std::filesystem::hard_link_count(dpath_to_host(p), lec);
    fs_write_ec(ec, lec, "hard_link_count", p);
    return n;
}

DarwinPath d_fs_read_symlink(const DarwinPath* p, DarwinErrorCode* ec) {
    std::error_code lec;
    const std::filesystem::path target = std::filesystem::read_symlink(dpath_to_host(p), lec);
    fs_write_ec(ec, lec, "read_symlink", p);  // before the path is made: it may throw
    return darwin_path(target);
}

// The target of a symbolic link is a text: one relative to the link's folder stays as the game gave it.
void d_fs_create_symlink(const DarwinPath* to, const DarwinPath* link, DarwinErrorCode* ec) {
    std::error_code lec;
    const std::filesystem::path host = dpath_to_host(link);
    const std::string_view text(to->pn.data(), to->pn.size());
    std::filesystem::create_symlink(text.starts_with('/') ? dpath_to_host(to) : std::filesystem::path(text), host, lec);
    if (!lec) note_host_path_changed(host.string());
    fs_write_ec(ec, lec, "create_symlink", to, link);
}

void d_fs_copy_symlink(const DarwinPath* from, const DarwinPath* to, DarwinErrorCode* ec) {
    std::error_code lec;
    const std::filesystem::path host = dpath_to_host(to);
    std::filesystem::copy_symlink(dpath_to_host(from), host, lec);
    if (!lec) note_host_path_changed(host.string());
    fs_write_ec(ec, lec, "copy_symlink", from, to);
}

void d_fs_create_hard_link(const DarwinPath* to, const DarwinPath* link, DarwinErrorCode* ec) {
    std::error_code lec;
    const std::filesystem::path host = dpath_to_host(link);
    std::filesystem::create_hard_link(dpath_to_host(to), host, lec);
    if (!lec) note_host_path_changed(host.string());
    fs_write_ec(ec, lec, "create_hard_link", to, link);
}

void d_fs_set_current_path(const DarwinPath* p, DarwinErrorCode* ec) {
    std::error_code lec;
    std::filesystem::current_path(dpath_to_host(p), lec);
    fs_write_ec(ec, lec, "current_path", p);
}

// directory_entry::refresh(): with an empty cache (what DarwinDirEntry starts with) its getters ask the file themselves,
// so only the question whether it can be reached is left.
DarwinErrorCode d_fs_entry_refresh(DarwinDirEntry* e) {
    DarwinDirEntry blank;
    blank.p = e->p;
    *e = blank;
    std::error_code lec;
    (void)std::filesystem::symlink_status(dpath_to_host(&e->p), lec);
    return darwin_code(lec);
}

DarwinPath dpath_lexically_normal(const DarwinPath* self) {
    return darwin_path(std::filesystem::path(std::string_view(self->pn.data(), self->pn.size())).lexically_normal());
}

// recursive_directory_iterator: { shared_ptr<__shared_imp>, bool __rec_ }; the first is the runtime's own.
struct DarwinTreeStream {
    std::vector<std::unique_ptr<DarwinDirStream>> open;  // the folders down to the current entry
    unsigned opts = 0;
};
struct DarwinTreeIter {
    std::shared_ptr<DarwinTreeStream> imp;
    bool recurse = true;  // disable_recursion_pending() clears it, inline
};

// Opens `guest` (`host` on this device) below the current entry; false when it is empty or `lec` says why not.
bool tree_enter(DarwinTreeStream& t, const std::filesystem::path& host, std::string guest, std::error_code& lec) {
    std::filesystem::directory_iterator it(host, static_cast<std::filesystem::directory_options>(t.opts), lec);
    if (lec || it == std::filesystem::directory_iterator()) return false;
    auto s = std::make_unique<DarwinDirStream>();
    s->it = std::move(it);
    s->guest_dir = std::move(guest);
    s->sync_entry();
    t.open.push_back(std::move(s));
    return true;
}

void* d_fs_tree_ctor(DarwinTreeIter* self, const DarwinPath* p, unsigned char opts, DarwinErrorCode* ec) {
    std::error_code lec;
    auto t = std::make_shared<DarwinTreeStream>();
    t->opts = opts;
    const bool any = tree_enter(*t, dpath_to_host(p), std::string(p->pn.data(), p->pn.size()), lec);
    fs_write_ec(ec, lec, "recursive_directory_iterator", p);
    new (self) DarwinTreeIter{any ? std::move(t) : nullptr, true};
    return self;
}

// The next entry of the innermost folder that has one; past the last the iterator is the end.
void d_fs_tree_advance(DarwinTreeIter* self, DarwinErrorCode* ec) {
    std::error_code lec;
    auto& open = self->imp->open;
    while (!open.empty()) {
        DarwinDirStream& s = *open.back();
        s.it.increment(lec);
        if (lec) break;
        if (s.it != std::filesystem::directory_iterator()) {
            s.sync_entry();
            if (ec) *ec = darwin_code({});
            return;
        }
        open.pop_back();
    }
    self->imp.reset();
    fs_write_ec(ec, lec, "recursive_directory_iterator::operator++()");
}

DarwinTreeIter* d_fs_tree_increment(DarwinTreeIter* self, DarwinErrorCode* ec) {
    if (self->recurse) {
        DarwinTreeStream& t = *self->imp;
        const std::filesystem::directory_entry& e = *t.open.back()->it;
        std::error_code ignored, lec;
        const bool link = e.is_symlink(ignored);
        const bool follow = (t.opts & static_cast<unsigned>(std::filesystem::directory_options::follow_directory_symlink)) != 0;
        if ((!link || follow) && e.is_directory(ignored)) {
            const DarwinString& name = t.open.back()->entry.p.pn;
            if (tree_enter(t, e.path(), std::string(name.data(), name.size()), lec)) {
                if (ec) *ec = darwin_code({});
                return self;
            }
            if (lec) {
                self->imp.reset();
                fs_write_ec(ec, lec, "recursive_directory_iterator::operator++()");
                return self;
            }
        }
    }
    self->recurse = true;
    d_fs_tree_advance(self, ec);
    return self;
}

void d_fs_tree_pop(DarwinTreeIter* self, DarwinErrorCode* ec) {
    self->imp->open.pop_back();
    d_fs_tree_advance(self, ec);
}
const DarwinDirEntry* d_fs_tree_deref(const DarwinTreeIter* self) { return &self->imp->open.back()->entry; }
int d_fs_tree_depth(const DarwinTreeIter* self) { return static_cast<int>(self->imp->open.size()) - 1; }
unsigned char d_fs_tree_options(const DarwinTreeIter* self) { return static_cast<unsigned char>(self->imp->opts); }

template <typename Reg>
void register_libcxx_filesystem(const Reg& reg) {
    const auto op = [&](const char* tail, auto* fn) {
        reg((std::string("__ZNSt3__14__fs10filesystem") + tail).c_str(), fn);
    };
    const auto method = [&](const char* tail, auto* fn) {
        reg((std::string("__ZNKSt3__14__fs10filesystem") + tail).c_str(), fn);
    };
    op("8__removeERKNS1_4pathEPNS_10error_codeE", &d_fs_remove);
    op("12__remove_allERKNS1_4pathEPNS_10error_codeE", &d_fs_remove_all);
    op("8__renameERKNS1_4pathES4_PNS_10error_codeE", &d_fs_rename);
    op("18__create_directoryERKNS1_4pathEPNS_10error_codeE", &d_fs_create_directory);
    op("18__create_directoryERKNS1_4pathES4_PNS_10error_codeE", &d_fs_create_directory_like);
    op("6__copyERKNS1_4pathES4_NS1_12copy_optionsEPNS_10error_codeE", &d_fs_copy);
    op("13__resize_fileERKNS1_4pathEmPNS_10error_codeE", &d_fs_resize_file);
    op("13__permissionsERKNS1_4pathENS1_5permsENS1_12perm_optionsEPNS_10error_codeE", &d_fs_permissions);
    op("17__last_write_timeERKNS1_4pathENS_6chrono10time_pointINS1_16_FilesystemClockENS5_8durationInNS_5ratioILl1ELl1000000000"
       "EEEEEEEPNS_10error_codeE", &d_fs_set_last_write_time);
    op("13__fs_is_emptyERKNS1_4pathEPNS_10error_codeE", &d_fs_is_empty);
    op("12__equivalentERKNS1_4pathES4_PNS_10error_codeE", &d_fs_equivalent);
    op("17__hard_link_countERKNS1_4pathEPNS_10error_codeE", &d_fs_hard_link_count);
    op("14__read_symlinkERKNS1_4pathEPNS_10error_codeE", &d_fs_read_symlink);
    op("16__create_symlinkERKNS1_4pathES4_PNS_10error_codeE", &d_fs_create_symlink);
    op("26__create_directory_symlinkERKNS1_4pathES4_PNS_10error_codeE", &d_fs_create_symlink);
    op("14__copy_symlinkERKNS1_4pathES4_PNS_10error_codeE", &d_fs_copy_symlink);
    op("18__create_hard_linkERKNS1_4pathES4_PNS_10error_codeE", &d_fs_create_hard_link);
    op("14__current_pathERKNS1_4pathEPNS_10error_codeE", &d_fs_set_current_path);
    op("15directory_entry12__do_refreshEv", &d_fs_entry_refresh);
    method("4path16lexically_normalEv", &dpath_lexically_normal);
    for (const char* ctor : {"C1", "C2"}) {
        op((std::string("28recursive_directory_iterator") + ctor + "ERKNS1_4pathENS1_17directory_optionsEPNS_10error_codeE").c_str(),
           &d_fs_tree_ctor);
    }
    op("28recursive_directory_iterator11__incrementEPNS_10error_codeE", &d_fs_tree_increment);
    op("28recursive_directory_iterator5__popEPNS_10error_codeE", &d_fs_tree_pop);
    method("28recursive_directory_iterator13__dereferenceEv", &d_fs_tree_deref);
    method("28recursive_directory_iterator5depthEv", &d_fs_tree_depth);
    method("28recursive_directory_iterator7optionsEv", &d_fs_tree_options);
}
