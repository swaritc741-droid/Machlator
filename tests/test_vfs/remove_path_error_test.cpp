// remove_path must keep the real lstat error. A path below a file gives ENOTDIR and a path below an unreadable
// folder gives EACCES; neither is ENOENT. The real runtime/vfs/net_vfs.cpp is included below with NetCache stubbed,
// as in the whiteout overlay test: these paths are local metadata checks and never use the network.

#include "../../runtime/vfs/net_vfs.cpp"

#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <utility>

namespace fs = std::filesystem;

namespace machlator {
LogLevel min_log_level() { return LogLevel::Error; }
void log_msg(LogLevel, const char*, const char*, ...) {}
bool log_first_time(const char*) { return true; }
}  // namespace machlator

namespace machlator::vfs {

NetConn::~NetConn() = default;

NetCache::NetCache(NetCacheConfig cfg) : cfg_(std::move(cfg)) {
    dir_ = cfg_.game_dir + "/netcache";
    tree_ = dir_ + "/tree";
}
NetCache::~NetCache() = default;
bool NetCache::open(std::string&) { return true; }
void NetCache::start_prefetcher() {}
NetCache::File* NetCache::find(const std::string&) const { return nullptr; }
void NetCache::for_each_file(const std::function<void(File&)>&) {}
bool NetCache::ensure(File*, uint64_t, uint64_t, bool) { return true; }
bool NetCache::complete(const File*) const { return true; }
void NetCache::prefetch(File*, uint64_t, uint64_t) {}
ssize_t NetCache::read_guarded(File*, int fd, void* buf, size_t n, int64_t off, bool positional) {
    return positional ? ::pread(fd, buf, n, static_cast<off_t>(off)) : ::read(fd, buf, n);
}
void NetCache::save_index() {}
void NetCache::get_stats(NetCacheStats& s) const { s = NetCacheStats{}; }

namespace {

int g_checks = 0;
int g_failed = 0;

void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::fprintf(stderr, "FAIL: %s\n", what);
    }
}

void check_errno(int got, int want, const char* what) {
    ++g_checks;
    if (got != want) {
        ++g_failed;
        std::fprintf(stderr, "FAIL: %s: errno %d (%s), want %d (%s)\n", what, got, std::strerror(got), want,
                     std::strerror(want));
    }
}

void write_file(const fs::path& path, const char* text) {
    std::ofstream out(path, std::ios::binary);
    out << text;
}

}  // namespace
}  // namespace machlator::vfs

int main(int argc, char** argv) {
    using namespace machlator::vfs;
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s <empty test folder>\n", argv[0]);
        return 2;
    }
    const fs::path root = fs::absolute(argv[1]);
    const fs::path netcache = root / "netcache";
    const fs::path tree = netcache / "tree";
    const fs::path overlay = root / "overlay";
    fs::create_directories(tree);
    fs::create_directories(overlay);

    auto owned = std::make_unique<Mount>();
    Mount* m = owned.get();
    NetCacheConfig cache_cfg;
    cache_cfg.game_dir = root.string();
    m->cache = std::make_unique<NetCache>(cache_cfg);
    m->tree = tree.string();
    m->overlay = overlay.string();
    m->tree_real = fs::canonical(tree).string();
    m->overlay_real = fs::canonical(overlay).string();
    m->whiteout_file = (netcache / "whiteouts.txt").string();
    g_mount.store(m, std::memory_order_release);

    int err = 0;
    check(remove_path((tree / "absent.txt").string(), false, err), "an absent path is handled by the network overlay");
    check_errno(err, ENOENT, "an absent path still tells ENOENT");

    write_file(tree / "notdir", "a file, not a folder");
    err = 0;
    check(remove_path((tree / "notdir" / "child.txt").string(), false, err), "the notdir path is handled");
    check_errno(err, ENOTDIR, "lstat below a file keeps ENOTDIR");

    fs::create_directories(tree / "closed");
    fs::create_directories(overlay / "closed");
    ::chmod((tree / "closed").c_str(), 0);
    ::chmod((overlay / "closed").c_str(), 0);
    struct stat probe {};
    errno = 0;
    const int probe_rc = ::lstat((tree / "closed" / "secret.txt").c_str(), &probe);
    if (probe_rc != 0 && errno == EACCES) {
        err = 0;
        check(remove_path((tree / "closed" / "secret.txt").string(), false, err), "the unreadable path is handled");
        check_errno(err, EACCES, "lstat below an unreadable folder keeps EACCES");
    } else {
        std::printf("remove_path error test: EACCES case skipped (probe rc %d, errno %d)\n", probe_rc, errno);
    }
    ::chmod((tree / "closed").c_str(), 0700);
    ::chmod((overlay / "closed").c_str(), 0700);

    g_mount.store(nullptr, std::memory_order_release);
    std::printf("remove_path error test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
