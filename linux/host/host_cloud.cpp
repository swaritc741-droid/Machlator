#include "host_cloud.hpp"
#include "host_cloud_internal.hpp"

#include <dlfcn.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace machlator::linux_host {
// Shared with the two-way sync (host_autocloud.cpp, host_cloud_internal.hpp).
namespace cloud_detail {

constexpr const char* kCloudFile = "machlator-home.mlrcloud";
constexpr char kMagic[8] = {'M', 'L', 'R', 'C', 'L', 'D', '0', '1'};
constexpr size_t kMaxBytes = 64u << 20;

std::mutex g_mu;
std::string g_data_dir;
bool g_pushed = false;
bool g_pulled = false;  // cloud_pull done: before it, a push (Steam's Stop during the start) would race it

void say(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::fprintf(stderr, "machlator cloud: ");
    std::vfprintf(stderr, fmt, ap);
    std::fprintf(stderr, "\n");
    va_end(ap);
}

// Rebuilt by the game: not kept in the cloud.
bool skipped(const std::string& rel) {
    for (const char* prefix : {"Library/Caches/", "Library/Logs/", "Library/Saved Application State/", ".Trash/"}) {
        if (rel.rfind(prefix, 0) == 0) return true;
    }
    return false;
}

uint64_t fnv1a(const std::vector<uint8_t>& b) {
    uint64_t h = 1469598103934665603ull;
    for (uint8_t c : b) h = (h ^ c) * 1099511628211ull;
    return h;
}

template <typename T>
void put(std::vector<uint8_t>& out, T v) {
    const auto* p = reinterpret_cast<const uint8_t*>(&v);
    out.insert(out.end(), p, p + sizeof(v));
}
template <typename T>
bool get(const std::vector<uint8_t>& in, size_t& at, T& v) {
    if (in.size() - at < sizeof(v)) return false;
    std::memcpy(&v, in.data() + at, sizeof(v));
    at += sizeof(v);
    return true;
}

// The home as one file: magic, then per file (sorted by path) u32 path length, path, i64 mtime, u64 size, bytes.
// False when a file of the home could not be read: an archive without it would delete it on the other devices.
bool pack(const fs::path& home, std::vector<uint8_t>& out, size_t* files) {
    out.assign(kMagic, kMagic + sizeof(kMagic));
    *files = 0;
    std::error_code ec;
    if (!fs::is_directory(home, ec)) return true;
    std::vector<std::string> rels;
    // A folder that cannot be read fails the walk too: its files would be missing from the archive. Folders that are
    // never kept are not entered.
    fs::path at = home;
    for (auto it = fs::recursive_directory_iterator(home, ec); !ec && it != fs::recursive_directory_iterator();
         it.increment(ec)) {
        at = it->path();
        const std::string rel = at.lexically_relative(home).generic_string();
        const fs::file_status st = it->symlink_status(ec);  // links are never followed, nor kept
        if (ec) break;
        if (fs::is_directory(st)) {
            if (skipped(rel + "/")) it.disable_recursion_pending();
        } else if (fs::is_regular_file(st) && !skipped(rel)) {
            rels.push_back(rel);
        }
    }
    if (ec) {
        say("the home could not be listed: %s (%s)", at.c_str(), ec.message().c_str());
        return false;
    }
    std::sort(rels.begin(), rels.end());
    for (const std::string& rel : rels) {
        const fs::path p = home / rel;
        std::ifstream f(p, std::ios::binary);
        std::vector<uint8_t> data;
        if (f) data.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        if (!f && !f.eof()) {
            say("%s could not be read", rel.c_str());
            return false;
        }
        struct stat st {};
        const int64_t mtime = ::stat(p.c_str(), &st) == 0 ? static_cast<int64_t>(st.st_mtime) : 0;
        put(out, static_cast<uint32_t>(rel.size()));
        out.insert(out.end(), rel.begin(), rel.end());
        put(out, mtime);
        put(out, static_cast<uint64_t>(data.size()));
        out.insert(out.end(), data.begin(), data.end());
        ++*files;
    }
    return true;
}

// Written beside the target and moved in, so a failed write leaves no half file.
bool write_file(const std::string& path, const std::vector<uint8_t>& data) {
    const std::string tmp = path + ".part";
    {
        std::error_code dir_ec;
        fs::create_directories(fs::path(path).parent_path(), dir_ec);
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        f.close();
        if (!f) {
            std::error_code ec;
            fs::remove(tmp, ec);
            return false;
        }
    }
    std::error_code ec;
    fs::rename(tmp, path, ec);
    return !ec;
}

// The home as this device had it, kept in the data folder as <kind>-<time>.mlrcloud under a name no other copy has.
// False when it could not be written.
bool keep_home(const std::string& data_dir, const char* kind, const std::vector<uint8_t>& local, std::string& path) {
    const std::string stem = data_dir + "/" + kind + "-" + std::to_string(std::time(nullptr));
    std::error_code ec;
    path = stem + ".mlrcloud";
    for (int n = 1; fs::exists(path, ec) || ec; ++n) {
        if (ec) return false;
        path = stem + "-" + std::to_string(n) + ".mlrcloud";
    }
    return write_file(path, local);
}

bool safe_rel(const std::string& rel) {
    if (rel.empty() || rel[0] == '/') return false;
    for (const auto& part : fs::path(rel)) {
        if (part == ".." || part == ".") return false;
    }
    return true;
}

struct Entry {
    std::string rel;
    int64_t mtime;
    size_t at, size;
};

// The whole archive is read before anything is written: a damaged copy leaves the home untouched.
bool parse(const std::vector<uint8_t>& in, std::vector<Entry>& out) {
    if (in.size() < sizeof(kMagic) || std::memcmp(in.data(), kMagic, sizeof(kMagic)) != 0) return false;
    size_t at = sizeof(kMagic);
    while (at < in.size()) {
        uint32_t len = 0;
        int64_t mtime = 0;
        uint64_t size = 0;
        if (!get(in, at, len) || in.size() - at < len) return false;
        std::string rel(reinterpret_cast<const char*>(in.data() + at), len);
        at += len;
        if (!get(in, at, mtime) || !get(in, at, size) || in.size() - at < size || !safe_rel(rel)) return false;
        if (!skipped(rel)) out.push_back({std::move(rel), mtime, at, static_cast<size_t>(size)});
        at += size;
    }
    return true;
}

// The home becomes the archive: every file is staged beside its place first, then all are moved in, then files the
// archive does not have (deleted on the device that uploaded it) are removed. Null when done, else what went wrong.
const char* unpack(const std::vector<uint8_t>& in, const std::vector<Entry>& entries, const fs::path& home) {
    std::vector<fs::path> staged;
    auto drop_staged = [&] {
        std::error_code ec;
        for (const fs::path& t : staged) fs::remove(t, ec);
    };
    for (const Entry& e : entries) {
        const fs::path p = home / e.rel;
        std::error_code ec;
        fs::create_directories(p.parent_path(), ec);
        const fs::path tmp = p.string() + ".mlrcloud-part";
        staged.push_back(tmp);
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(in.data() + e.at), static_cast<std::streamsize>(e.size));
        f.close();
        if (!f) {
            drop_staged();
            return "a file could not be written: the home was left as it is";
        }
    }
    std::vector<std::string> keep;
    for (size_t i = 0; i < entries.size(); ++i) {
        const fs::path p = home / entries[i].rel;
        std::error_code ec;
        fs::rename(staged[i], p, ec);
        if (ec) {
            drop_staged();
            return "a file could not be moved into place: the home is partly the cloud's";
        }
        const struct timespec times[2] = {{entries[i].mtime, 0}, {entries[i].mtime, 0}};
        ::utimensat(AT_FDCWD, p.c_str(), times, 0);
        keep.push_back(entries[i].rel);
    }
    std::sort(keep.begin(), keep.end());
    std::vector<fs::path> gone;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(home, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (!it->is_regular_file(ec) || it->is_symlink(ec)) continue;
        const std::string rel = fs::relative(it->path(), home, ec).generic_string();
        if (!ec && !rel.empty() && !skipped(rel) && !std::binary_search(keep.begin(), keep.end(), rel)) {
            gone.push_back(it->path());
        }
    }
    for (const fs::path& p : gone) fs::remove(p, ec);
    return nullptr;
}

// A connection to the game's Steam client. ISteamClient017: 0 CreateSteamPipe, 1 BReleaseSteamPipe,
// 2 ConnectToGlobalUser, 4 ReleaseUser, 12 GetISteamGenericInterface.
class Session {
public:
    Session() = default;
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    ~Session() {
        if (user_) call<void, int32_t, int32_t>(client_, 4, pipe_, user_);
        if (pipe_) call<bool, int32_t>(client_, 1, pipe_);
    }
    // False without a client.
    bool open() {
        const char* lib = std::getenv("MACHLATOR_STEAM_LIBDIR");
        if (!lib || !*lib) return false;
        void* h = dlopen((std::string(lib) + "/steamclient.so").c_str(), RTLD_NOW | RTLD_GLOBAL);
        auto create = h ? reinterpret_cast<void* (*)(const char*, int*)>(dlsym(h, "CreateInterface")) : nullptr;
        int rc = 0;
        client_ = create ? create("SteamClient017", &rc) : nullptr;
        if (!client_) return false;
        pipe_ = call<int32_t>(client_, 0);
        user_ = pipe_ ? call<int32_t, int32_t>(client_, 2, pipe_) : 0;
        return true;
    }
    // Null without a signed-in user (signed in stays so offline).
    void* get(const char* version) const {
        return user_ ? call<void*, int32_t, int32_t, const char*>(client_, 12, user_, pipe_, version) : nullptr;
    }
    template <typename R, typename... A>
    static R call(void* obj, int slot, A... a) {
        return reinterpret_cast<R (*)(void*, A...)>((*static_cast<void***>(obj))[slot])(obj, a...);
    }

private:
    void* client_ = nullptr;
    int32_t pipe_ = 0, user_ = 0;
};

bool same(const std::string& a, const char* b) { return strcasecmp(a.c_str(), b) == 0; }

// Where a Mac root of the rules is in the Mac home; nullptr for roots not in the home (gameinstall).
const char* mac_root(const std::string& root) {
    if (same(root, "MacHome")) return "";
    if (same(root, "MacAppSupport")) return "Library/Application Support";
    if (same(root, "MacDocuments")) return "Documents";
    return nullptr;
}

// Every `from` in s (case ignored, as the rules' tokens and Windows paths vary in case) replaced by `to`.
std::string replace_all(std::string s, const std::string& from, const std::string& to) {
    for (size_t i = 0; !from.empty() && i + from.size() <= s.size();) {
        if (strncasecmp(s.c_str() + i, from.c_str(), from.size()) != 0) {
            ++i;
            continue;
        }
        s.replace(i, from.size(), to);
        i += to.size();
    }
    return s;
}

std::string slashes(std::string s) {
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}

// A rule's path below its root ("" for the root itself; "." parts dropped, as CrossCode's path is "."), or false
// when it would leave the root.
bool below_root(const std::string& s, std::string& out) {
    out.clear();
    for (const auto& part : fs::path(slashes(s))) {
        const std::string p = part.string();
        if (p.empty() || p == "/" || p == ".") continue;
        if (!out.empty()) out += '/';
        out += p;
    }
    return out.empty() || safe_rel(out);
}

std::string state_path() { return g_data_dir + "/cloud.state"; }
uint64_t read_state() {
    std::ifstream f(state_path());
    unsigned long long h = 0;
    return (f >> std::hex >> h) ? h : 0;
}
void write_state(uint64_t h) {
    std::ofstream f(state_path(), std::ios::trunc);
    f << std::hex << h << "\n";
}

// A file of the Windows build copied into the home. It is written beside its place and then moved in, without
// replacing anything unless `over`: a copy cut short (the process killed) is never taken for the game's own save at the
// next start, and a save the game made meanwhile under the same name is kept. A copy that failed sets `failed`.
bool copy_save(const fs::path& from, const fs::path& to, bool over, bool& failed) {
    std::error_code ec;
    if (!over && fs::exists(to, ec)) return false;
    const fs::path part = to.string() + ".mlrcloud-part";
    fs::create_directories(to.parent_path(), ec);
    if (!ec) fs::copy_file(from, part, fs::copy_options::overwrite_existing, ec);
    // The save's own time, as Steam gives a file it downloads: a game may continue from its newest save.
    if (std::error_code e2; !ec) {
        const auto t = fs::last_write_time(from, e2);
        if (!e2) fs::last_write_time(part, t, e2);  // without it the copy is still the save
    }
    int err = ec.value();
    if (!ec) {
        int rc = ::renameat2(AT_FDCWD, part.c_str(), AT_FDCWD, to.c_str(), over ? 0 : RENAME_NOREPLACE);
        // A file system without RENAME_NOREPLACE (NFS): a hard link does not replace a file either.
        if (rc != 0 && errno == EINVAL && !over) rc = ::link(part.c_str(), to.c_str());
        err = errno;
        if (rc == 0) {
            fs::remove(part, ec);  // the link's other name; nothing after a rename
            return true;
        }
    }
    fs::remove(part, ec);
    if (err == EEXIST) return false;  // made by the game meanwhile: its own
    failed = true;
    say("a save file of the Windows build could not be copied to %s (%s)", to.c_str(), std::strerror(err));
    return false;
}

// A folder of the Windows build's saves that could not be read: the import is not done.
void unread(const fs::path& p, const std::error_code& ec, bool& failed) {
    failed = true;
    say("the Windows build's saves in %s could not be read (%s)", p.c_str(), ec.message().c_str());
}

// How far the import of the Windows build's saves got, kept in the data folder: "done" once they were taken, so a save
// the player deleted stays deleted; "retry" while it runs and after a copy failed, so it is tried again at every start
// until it works, also when the home was kept in the cloud meanwhile; "forced" from the start of an import the player
// asked for (MACHLATOR_CLOUD_SAVES=import), which replaces saves and so is never repeated by itself, even when a copy
// failed. No file before the first import.
std::string import_path() { return g_data_dir + "/cloud.windows-import"; }
std::string import_progress() {
    std::string s;
    std::ifstream(import_path()) >> s;
    return s;
}

// MACHLATOR_CLOUD_SAVES from the launch options: "import" (import_windows_saves), "sync" (host_autocloud.cpp), or ""
// (unset, or a value this build does not know, which is logged once).
std::string cloud_saves_mode() {
    static const std::string mode = [] {
        const char* v = std::getenv("MACHLATOR_CLOUD_SAVES");
        if (!v || !*v) return std::string();
        if (std::strcmp(v, "import") == 0 || std::strcmp(v, "sync") == 0) return std::string(v);
        say("MACHLATOR_CLOUD_SAVES=%s is not known (import, sync): not used", v);
        return std::string();
    }();
    return mode;
}

// An error that leaves it open whether a folder has files: not "there is no such folder".
bool unreadable(const std::error_code& ec) {
    return ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory;
}

// Steam's folder for a root in its copy of the Auto-Cloud files, named as Steam writes it, which a rule may not
// (gameinstall: GameInstall). `ec` is set when the copy could not be listed.
fs::path ac_folder(const fs::path& ac, const std::string& root, std::error_code& ec) {
    for (auto it = fs::directory_iterator(ac, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        if (same(it->path().filename().string(), root.c_str())) return it->path();
    }
    return ac / root;
}

// A userdata folder of a Steam account: its account id, or 0 (account_of).
bool account_folder(const std::string& name) {
    return !name.empty() && name.find_first_not_of("0123456789") == std::string::npos;
}

// The Steam account whose saves a userdata folder holds. Steam sets a game's saves aside under userdata/0 when it has
// no account at hand as the game changes platform, and their paths still name the account: the one Steam was last
// signed in with (whose localconfig.vdf it wrote last).
std::string account_of(const fs::path& client, const fs::path& user) {
    std::string account = user.filename().string();
    if (account != "0") return account;
    fs::file_time_type newest{};
    std::error_code ec;
    for (auto it = fs::directory_iterator(client / "userdata", ec); !ec && it != fs::directory_iterator();
         it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name == "0" || !account_folder(name)) continue;
        std::error_code e2;
        const auto t = fs::last_write_time(it->path() / "config" / "localconfig.vdf", e2);
        if (e2) continue;
        if (account == "0" || t > newest) {
            account = name;
            newest = t;
        }
    }
    return account;
}

// The game's Steam Cloud rules ("ufs" of its app info: savefiles, and the rootoverrides for MacOS with their addpath
// and pathtransforms) as Steam's Mac client reads them, with the account's tokens filled: for each rule, where its
// files are in the cloud (root and path) and where in the Mac home. Only what the game declares for macOS: a root that
// is not a Mac one and has no override for it has no place there (the developer did not say its files are the Mac
// build's too), and a rule its platforms keep to other systems is left out, as Steam does. Steam's client is asked for
// each value (ISteamApps001: 0 GetAppData), since the format of the files it keeps them in changes between its
// versions. False (logged) when it could not be asked.
bool cloud_rules(uint32_t appid, const std::string& account, std::vector<CloudRule>& out) {
    out.clear();
    Session steam;
    void* apps = steam.open() ? steam.get("STEAMAPPS_INTERFACE_VERSION001") : nullptr;
    if (!apps) {
        say("Steam could not be asked for the game's Steam Cloud rules");
        return false;
    }
    // A value by its path below "ufs", empty when the game has none. The numbers of a list's entries can have gaps.
    auto value = [&](const std::string& path) {
        char buf[4096] = {};
        Session::call<int32_t, uint32_t, const char*, char*, int32_t>(apps, 0, appid, ("ufs/" + path).c_str(), buf,
                                                                      sizeof(buf));
        buf[sizeof(buf) - 1] = '\0';
        return std::string(buf);
    };
    // More than any game has: the highest numbers seen are 52 for a rule, 5 for the entries of the other lists.
    constexpr int kRules = 128, kEntries = 16;
    // Where files of a root are on a Mac: an override for macOS, or a Mac root itself (no other field set).
    struct Place {
        std::string from, root, add;
        std::vector<std::pair<std::string, std::string>> transforms;  // find, replace
    };
    std::vector<Place> places;
    for (int i = 0; i < kEntries; ++i) {
        const std::string at = "rootoverrides/" + std::to_string(i) + "/", from = value(at + "root");
        if (from.empty() || !same(value(at + "os"), "MacOS") || value(at + "oscompare") == "!=") continue;
        Place p{from, value(at + "useinstead"), value(at + "addpath"), {}};
        for (int k = 0; k < kEntries; ++k) {
            const std::string t = at + "pathtransforms/" + std::to_string(k) + "/";
            p.transforms.emplace_back(slashes(value(t + "find")), slashes(value(t + "replace")));
        }
        places.push_back(std::move(p));
    }
    const std::string steam64 = std::to_string(76561197960265728ull + std::strtoull(account.c_str(), nullptr, 10));
    auto tokens = [&](std::string s) {
        return replace_all(replace_all(std::move(s), "{64BitSteamID}", steam64), "{Steam3AccountID}", account);
    };
    for (int i = 0; i < kRules; ++i) {
        const std::string rule = "savefiles/" + std::to_string(i) + "/", root = value(rule + "root");
        if (root.empty() || root.find_first_of("/\\.%") != std::string::npos) continue;
        uint32_t platforms = 0;
        bool limited = false;
        for (int k = 0; k < kEntries; ++k) {
            const std::string system = value(rule + "platforms/" + std::to_string(k));
            limited |= !system.empty();
            if (same(system, "all")) platforms = kAllPlatforms;
            if (same(system, "Windows")) platforms |= 1;
            if (same(system, "MacOS")) platforms |= 2;
            if (same(system, "Linux")) platforms |= 4;
        }
        if (!limited) platforms = kAllPlatforms;
        if (!(platforms & 2)) continue;  // Disco Elysium keeps its Windows settings to Windows
        Place place{root, root, "", {}};
        for (const Place& p : places) {
            if (same(p.from, root.c_str())) place = p;
        }
        const char* to_root = mac_root(place.root);
        if (!to_root) continue;
        // The transforms see the path as written, tokens included (their `find` may hold one). An empty `find` names
        // the root itself (The Drifter: its saves at the root of the install folder go into a folder of Application
        // Support); with a path below the root its meaning is unknown, and the rule is left out.
        const std::string path = value(rule + "path");
        std::string mac_path = slashes(path);
        bool unknown = false;
        for (const auto& [find, replace] : place.transforms) {
            std::string below;
            if (!find.empty()) {
                mac_path = replace_all(mac_path, find, replace);
            } else if (replace.empty()) {
                continue;
            } else if (below_root(mac_path, below) && below.empty()) {
                mac_path = replace;
            } else {
                unknown = true;
            }
        }
        std::string from, to, add;
        if (unknown) continue;
        if (!below_root(tokens(path), from) || !below_root(tokens(mac_path), to) ||
            !below_root(tokens(place.add), add)) {
            continue;
        }
        // Windows wildcards: "*.*" takes every file, a dot or not.
        std::string pattern = value(rule + "pattern");
        if (pattern.empty() || pattern == "*.*") pattern = "*";
        const std::string mac = (fs::path(to_root) / add / to).lexically_normal().generic_string();
        out.push_back({root, from, mac == "." ? std::string() : mac, pattern, value(rule + "recursive") == "1",
                       platforms});
    }
    return true;
}

// Copies the game's Auto-Cloud files that Steam set aside when the game moved from Proton to this tool (Steam copies
// them from the prefix to <client>/userdata/<user, or 0>/<app>/ac/<root>/<path>, and back if the game returns to
// Proton; it does not download the cloud's files there) to where its Mac build keeps them, by the game's Steam Cloud
// rules (cloud_rules). True when a rule found a Windows file.
bool import_by_cloud_rules(const fs::path& home, const fs::path& user, const std::string& app,
                           const std::vector<CloudRule>& rules, Take take, bool& failed) {
    bool found = false;
    for (const CloudRule& rule : rules) {
        std::error_code ec;
        const fs::path src = ac_folder(user / app / "ac", rule.root, ec) / rule.from;
        if (unreadable(ec)) {
            unread(user / app / "ac", ec, failed);
            continue;
        }
        size_t copied = 0;
        for (auto it = fs::recursive_directory_iterator(src, ec); !ec && it != fs::recursive_directory_iterator();
             it.increment(ec)) {
            if (!rule.recursive) it.disable_recursion_pending();
            std::error_code e2;
            if (!it->is_regular_file(e2) ||
                fnmatch(rule.pattern.c_str(), it->path().filename().c_str(), FNM_CASEFOLD | FNM_NOESCAPE) != 0) {
                if (unreadable(e2)) unread(it->path(), e2, failed);
                continue;
            }
            found = true;
            if (take == Take::kLook) return true;
            // Where the home has the name in another case (a case-insensitive Mac file system), that file is the one.
            const fs::path to = resolve(home, (fs::path(rule.mac) / it->path().lexically_relative(src)).string());
            if (copy_save(it->path(), to, take == Take::kOver, failed)) ++copied;
        }
        // No files: no folder (or a file where the folder would be).
        if (unreadable(ec)) unread(src, ec, failed);
        if (copied) {
            say("%zu save file(s) of the Windows build taken from the copy Steam set aside (%s) into %s by the game's "
                "Steam Cloud rules", copied, src.c_str(), (home / rule.mac).c_str());
        }
    }
    return found;
}

// Whether a folder holds a file. One that could not be read through may: it is not taken for empty.
bool has_files(const fs::path& dir) {
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator();
         it.increment(ec)) {
        std::error_code e;
        if (it->is_regular_file(e) || unreadable(e)) return true;
    }
    return unreadable(ec);
}

// The path of `rel` in `home`, with each part spelled as a file or folder already there spells it, case aside.
fs::path resolve(const fs::path& home, const std::string& rel) {
    fs::path at = home;
    for (const auto& part : fs::path(rel)) {
        const std::string want = part.string();
        if (want.empty()) continue;
        std::error_code ec;
        if (fs::exists(at / want, ec)) {
            at /= want;
            continue;
        }
        std::string found = want;
        for (auto it = fs::directory_iterator(at, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
            if (same(it->path().filename().string(), want.c_str())) {
                found = it->path().filename().string();
                break;
            }
        }
        at /= found;
    }
    return at;
}

// The userdata folder whose copy of the game's Windows saves (set aside by Steam, import_by_cloud_rules) is the newest
// that has files, under any account's folder (also 0, account_of); empty when there is none.
fs::path windows_saves_folder(const fs::path& client, const std::string& app) {
    fs::path user_dir;
    fs::file_time_type newest_time{};
    std::error_code ec;
    for (auto it = fs::directory_iterator(client / "userdata", ec); !ec && it != fs::directory_iterator();
         it.increment(ec)) {
        std::error_code e2;
        const fs::path ac = it->path() / app / "ac";
        if (!account_folder(it->path().filename().string()) || !has_files(ac)) continue;
        const auto t = fs::last_write_time(ac, e2);
        if (user_dir.empty() || t > newest_time) {
            user_dir = it->path();
            newest_time = t;
        }
    }
    return user_dir;
}

// Saves of the game's Windows build, which Steam set aside when the game moved from Proton to this tool, go into the
// Mac home by the game's Steam Cloud rules (import_by_cloud_rules): once, before the game starts, into a home it has
// not used and that was never kept in the cloud, and again at the next start after a copy failed. Into a home the game
// has used only when the player asks (MACHLATOR_CLOUD_SAVES=import in the launch options), once, over the home's
// files of the same names, after the home was kept in the data folder as it was.
void import_windows_saves(const fs::path& home) {
    const char* client = std::getenv("STEAM_COMPAT_CLIENT_INSTALL_PATH");
    const char* app = std::getenv("SteamAppId");
    if (!client || !*client || !app || !*app) return;
    const bool forced = cloud_saves_mode() == "import";
    const std::string progress = import_progress();
    if (progress == "forced" || (!forced && progress == "done")) return;
    std::error_code ec;
    const fs::path user_dir = windows_saves_folder(client, app);
    std::vector<CloudRule> rules;
    // Without Steam's answer nothing is decided: a home still unused is asked about again at the next start.
    if (!user_dir.empty() && !cloud_rules(static_cast<uint32_t>(std::strtoul(app, nullptr, 10)),
                                          account_of(client, user_dir), rules)) {
        return;
    }
    bool failed = false;
    // Whether there are saves to take; a folder it could not read is reported, and left to the import itself.
    const auto any = [&] {
        bool unread_here = false;
        return !user_dir.empty() && import_by_cloud_rules(home, user_dir, app, rules, Take::kLook, unread_here);
    };
    // A home the game has used holds its own saves, wherever it chose to keep them, and a folder made for the Windows
    // saves can be taken for them: Cult of the Lamb, whose saves were under its bundle id, started a new game in the
    // folder its rules name for macOS once that folder was there.
    const bool fresh = progress == "retry" || (read_state() == 0 && !has_files(home));
    if (!forced && !fresh) {
        if (progress.empty() && any()) {
            say("the Windows build's saves were not taken, the game has used its Mac home: "
                "MACHLATOR_CLOUD_SAVES=import in the launch options takes them over the Mac saves of the same "
                "names, once, the home kept first");
        }
        return;
    }
    if (forced && !any()) {
        say("MACHLATOR_CLOUD_SAVES=import: no saves of this game's Windows build were found to take");
        return;
    }
    if (user_dir.empty()) return;
    // The home as it was, before files of the Windows build replace its own: in the archive's format.
    if (forced && has_files(home)) {
        std::vector<uint8_t> local;
        size_t files = 0;
        std::string kept;
        if (!pack(home, local, &files) || !keep_home(g_data_dir, "windows-import-backup", local, kept)) {
            say("MACHLATOR_CLOUD_SAVES=import: the home could not be kept in %s, so nothing was taken",
                g_data_dir.c_str());
            return;
        }
        say("MACHLATOR_CLOUD_SAVES=import: the home as it was is kept in %s", kept.c_str());
    }
    // "retry" while it runs, so an import cut short (the process killed) is taken up again whatever it left in the
    // home; "done" once a Windows save had its place there and every copy worked; no file when there was none. A forced
    // import is marked so before it copies: it is not taken up again over saves the game made after it.
    fs::create_directories(g_data_dir, ec);
    std::ofstream(import_path(), std::ios::trunc) << (forced ? "forced\n" : "retry\n");
    const bool found = import_by_cloud_rules(home, user_dir, app, rules, forced ? Take::kOver : Take::kNew, failed);
    if (failed) {
        if (forced) {
            say("the Windows build's saves were not all taken: delete %s to take them again", import_path().c_str());
        } else {
            say("the Windows build's saves were not all taken: tried again at the next start");
        }
        return;
    }
    if (forced) return;
    if (found) {
        std::ofstream(import_path(), std::ios::trunc) << "done\n";
    } else {
        fs::remove(import_path(), ec);
    }
}

// The game's Steam Cloud. ISteamRemoteStorage016: 0 FileWrite, 1 FileRead, 13 FileExists, 15 GetFileSize, 20 GetQuota,
// 21 IsCloudEnabledForAccount, 22 IsCloudEnabledForApp.
class Steam {
public:
    bool connect() {
        const char* lib = std::getenv("MACHLATOR_STEAM_LIBDIR");
        const char* app = std::getenv("SteamAppId");
        if (!lib || !*lib || !app || !*app) return false;
        if (!session_.open()) {
            say("no Steam client: nothing synced");
            return false;
        }
        rs_ = session_.get("STEAMREMOTESTORAGE_INTERFACE_VERSION016");
        if (!rs_) {
            say("the Steam client has no signed-in user: nothing synced");
            return false;
        }
        uint64_t total = 0;
        if (!call<bool, uint64_t*, uint64_t*>(20, &total, &avail_) || total == 0 || avail_ > total) {
            say("Steam Cloud answered no usable quota (total %llu, free %llu): nothing synced",
                static_cast<unsigned long long>(total), static_cast<unsigned long long>(avail_));
            return false;
        }
        if (!call<bool>(21) || !call<bool>(22)) {
            say("Steam Cloud is off for this account or game: nothing synced");
            return false;
        }
        return true;
    }
    bool exists() { return call<bool, const char*>(13, kCloudFile); }
    bool read(std::vector<uint8_t>& out) {
        const int32_t n = call<int32_t, const char*>(15, kCloudFile);
        if (n <= 0 || static_cast<size_t>(n) > kMaxBytes) return false;
        out.resize(static_cast<size_t>(n));
        return call<int32_t, const char*, void*, int32_t>(1, kCloudFile, out.data(), n) == n;
    }
    bool write(const std::vector<uint8_t>& data) {
        const uint64_t room = avail_ + (exists() ? static_cast<uint64_t>(call<int32_t, const char*>(15, kCloudFile)) : 0);
        if (data.size() > room || data.size() > kMaxBytes) {
            say("the home (%zu bytes) does not fit the game's Steam Cloud (%llu bytes free): not uploaded", data.size(),
                static_cast<unsigned long long>(room));
            return false;
        }
        return call<bool, const char*, const void*, int32_t>(0, kCloudFile, data.data(), static_cast<int32_t>(data.size()));
    }

private:
    template <typename R, typename... A>
    R call(int slot, A... a) {
        return Session::call<R, A...>(rs_, slot, a...);
    }
    Session session_;
    void* rs_ = nullptr;
    uint64_t avail_ = 0;
};

// The cloud's home taken when it changed since this device last took or uploaded it.
void pull(const std::string& data_dir) {
    Steam steam;
    if (!steam.connect()) return;
    if (!steam.exists()) {
        say("no home in the cloud yet");
        return;
    }
    std::vector<uint8_t> cloud;
    std::vector<Entry> entries;
    if (!steam.read(cloud)) {
        say("the cloud's home could not be read: left as it is");
        return;
    }
    if (!parse(cloud, entries)) {
        say("the cloud's home is damaged: left as it is");
        return;
    }
    const uint64_t synced = read_state(), cloud_hash = fnv1a(cloud);
    if (cloud_hash == synced) {
        say("home in step with the cloud");
        return;
    }
    const fs::path home = fs::path(data_dir) / "home";
    size_t local_files = 0;
    std::vector<uint8_t> local;
    if (!pack(home, local, &local_files)) {
        say("the cloud's home was not taken: the home here could not be backed up first");
        return;
    }
    if (fnv1a(local) == cloud_hash) {
        write_state(cloud_hash);
        return;
    }
    if (local_files > 0 && fnv1a(local) != synced) {
        // Changed here as well (or never synced): kept beside the home before the cloud's copy replaces it.
        std::string keep;
        if (!keep_home(data_dir, "cloud-conflict", local, keep)) {
            say("the cloud's home was not taken: the home changed here too and could not be kept as %s", keep.c_str());
            return;
        }
        say("the home changed here too: kept as %s", keep.c_str());
    }
    // Taking the cloud's copy replaces and removes files: the home as it was stays in one backup, whatever happened here.
    if (!write_file(data_dir + "/cloud-backup.mlrcloud", local)) {
        say("the cloud's home was not taken: %s/cloud-backup.mlrcloud could not be written", data_dir.c_str());
        return;
    }
    if (const char* err = unpack(cloud, entries, home)) {
        say("the cloud's home was not taken: %s", err);
        return;
    }
    write_state(cloud_hash);
    say("home taken from the cloud: %zu file(s), %zu bytes", entries.size(), cloud.size());
}

}  // namespace cloud_detail

using namespace cloud_detail;

namespace {
void pull_and_import(const std::string& data_dir) {
    // A game whose saves sync two-way with its Steam Cloud (host_autocloud.cpp) uses neither the archive nor the
    // import.
    bool pulled = false;
    if (autocloud_start(data_dir, [&] {
            pull(data_dir);
            pulled = true;
        })) {
        return;
    }
    if (!pulled) pull(data_dir);
    // Then, before the game makes saves of its own under the same names, the Windows build's saves, also offline (Steam
    // reports the cloud off, but they are on this disk). A home kept in the cloud meanwhile wins at the next online
    // start, and this one is kept beside it as a conflict file.
    import_windows_saves(fs::path(data_dir) / "home");
}
}  // namespace

void cloud_pull(const std::string& data_dir) {
    {
        std::lock_guard lk(g_mu);
        g_data_dir = data_dir;
    }
    pull_and_import(data_dir);
    std::lock_guard lk(g_mu);
    g_pulled = true;
}

void cloud_push() {
    std::lock_guard lk(g_mu);
    if (g_pushed || !g_pulled) return;
    g_pushed = true;
    if (autocloud_finish(g_data_dir)) return;
    const uint64_t synced = read_state();
    size_t files = 0;
    std::vector<uint8_t> local;
    if (!pack(fs::path(g_data_dir) / "home", local, &files)) {
        say("not uploaded: the cloud would lose the files that could not be read");
        return;
    }
    const uint64_t h = fnv1a(local);
    if (files == 0 || h == synced) return;
    Steam steam;
    if (!steam.connect()) return;
    // The cloud's copy is only replaced when it is the one this device last took or uploaded. Otherwise (this device never
    // took it, or another device uploaded since) the upload would delete the other device's saves.
    if (steam.exists()) {
        std::vector<uint8_t> cloud;
        const bool read = steam.read(cloud);
        if (read && fnv1a(cloud) == h) {
            write_state(h);
            return;
        }
        if (!read || fnv1a(cloud) != synced) {
            std::string keep;
            const bool kept = keep_home(g_data_dir, "cloud-conflict", local, keep);
            say("not uploaded: %s; this home %s %s", read ? "the cloud's home is not the one this device last took" :
                "the cloud's home could not be read", kept ? "is kept as" : "could not be kept as", keep.c_str());
            return;
        }
    }
    if (steam.write(local)) {
        write_state(h);
        say("home kept in the cloud: %zu file(s), %zu bytes", files, local.size());
    } else {
        say("the home could not be written to the cloud");
    }
}

}  // namespace machlator::linux_host
