// a delete or rename of a file that also exists in the PC's mirror is not told as done when its whiteout cannot
// be written. The failing write changes neither the whiteout set nor the game-visible files; after the file becomes
// writable again the same delete and rename write it and finish.
//
// The real runtime/vfs/net_vfs.cpp is included below. Its NetCache is stubbed because these paths copy and remove
// local files only: the mirror file is already on disk, so no network connection is part of the test.

#include "../../runtime/vfs/net_vfs.cpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <utility>
#include <vector>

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

void write_file(const fs::path& path, const char* text) {
    std::ofstream out(path, std::ios::binary);
    out << text;
}

std::string text_of(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

size_t count_line(const std::string& text, const std::string& wanted) {
    std::istringstream lines(text);
    std::string line;
    size_t n = 0;
    while (std::getline(lines, line)) n += line == wanted;
    return n;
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
    const fs::path whiteout_file = netcache / "whiteouts.txt";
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
    m->whiteout_file = whiteout_file.string();
    g_mount.store(m, std::memory_order_release);

    write_file(tree / "delete.txt", "pc delete");
    write_file(overlay / "delete.txt", "overlay delete");
    write_file(tree / "move.txt", "move data");

    // fopen/open of a directory as whiteouts.txt fails deterministically with EISDIR, without depending on permissions.
    fs::create_directory(whiteout_file);

    int err = -1;
    check(remove_path((tree / "delete.txt").string(), false, err), "the delete is handled by the network overlay");
    check(err == EISDIR, "the failed delete tells the whiteout write error");
    check(fs::exists(overlay / "delete.txt"), "the failed delete does not remove the overlay copy");
    check(m->whiteouts.empty(), "the failed delete does not change the whiteout set");
    check(m->wo_count.load() == 0, "the failed delete does not change the whiteout count");

    err = -1;
    check(rename_paths((tree / "move.txt").string(), (tree / "moved.txt").string(), err),
          "the rename is handled by the network overlay");
    check(err == EISDIR, "the failed rename tells the whiteout write error");
    check(!fs::exists(overlay / "moved.txt"), "the failed rename does not move the copy to the new name");
    check(m->whiteouts.empty(), "the failed rename does not change the whiteout set");
    check(m->wo_count.load() == 0, "the failed rename does not change the whiteout count");
    const std::string visible = map_path((tree / "move.txt").string());
    check(visible == (tree / "move.txt").string() || visible == (overlay / "move.txt").string(),
          "the failed rename leaves the source visible");

    fs::remove(whiteout_file);
    err = -1;
    check(remove_path((tree / "delete.txt").string(), false, err), "the retried delete is handled");
    check(err == 0, "the retried delete succeeds once the whiteout can be written");
    check(!fs::exists(overlay / "delete.txt"), "the retried delete removes the overlay copy");
    check(m->whiteouts.count("delete.txt") == 1, "the retried delete remembers the whiteout");

    err = -1;
    check(rename_paths((tree / "move.txt").string(), (tree / "moved.txt").string(), err), "the retried rename is handled");
    check(err == 0, "the retried rename succeeds once the whiteout can be written");
    check(!fs::exists(overlay / "move.txt"), "the retried rename moves the source copy away");
    check(text_of(overlay / "moved.txt") == "move data", "the retried rename leaves the data at the new name");
    check(m->whiteouts.count("move.txt") == 1, "the retried rename remembers the whiteout");

    // Once a whiteout is written, a rename that then fails leaves the copy at the old name: the whiteout is latent
    // there because the overlay copy is what the game sees, and the same rename can be tried again.
    write_file(tree / "block.txt", "blocked data");
    write_file(overlay / "blocked", "not a folder");
    err = -1;
    check(rename_paths((tree / "block.txt").string(), (tree / "blocked" / "renamed.txt").string(), err),
          "the blocked rename is handled by the network overlay");
    check(err != 0, "the blocked rename tells the rename error");
    check(text_of(overlay / "block.txt") == "blocked data", "the blocked rename leaves the copy at the old name");
    check(m->whiteouts.count("block.txt") == 1, "the blocked rename keeps the written whiteout in memory");
    check(map_path((tree / "block.txt").string()) == (overlay / "block.txt").string(),
          "the source stays visible after the blocked rename");
    fs::remove(overlay / "blocked");
    err = -1;
    check(rename_paths((tree / "block.txt").string(), (tree / "blocked" / "renamed.txt").string(), err),
          "the unblocked rename is handled");
    check(err == 0, "the unblocked rename succeeds");
    check(text_of(overlay / "blocked" / "renamed.txt") == "blocked data", "the unblocked rename moves the data");

    // a folder both the PC and the overlay have: moving only the overlay's half would hide the PC's files.
    fs::create_directories(tree / "both");
    fs::create_directories(overlay / "both");
    write_file(tree / "both" / "pc.txt", "pc");
    write_file(overlay / "both" / "game.txt", "game");
    err = -1;
    check(rename_paths((tree / "both").string(), (tree / "both2").string(), err), "the merged folder's rename is handled");
    check(err == EXDEV, "a folder the PC has too is refused like any folder of the PC");
    check(m->whiteouts.count("both") == 0 && fs::exists(overlay / "both" / "game.txt"), "the merged folder is left as it was");

    check(m->wo_count.load() == 3, "all successful whiteouts are counted");
    const std::string persisted = text_of(whiteout_file);
    check(count_line(persisted, "delete.txt") == 1, "the delete whiteout is persisted once");
    check(count_line(persisted, "move.txt") == 1, "the rename whiteout is persisted once");
    check(count_line(persisted, "block.txt") == 1, "the blocked rename's whiteout is persisted once");

    m->whiteouts.clear();
    m->wo_count = 0;
    m->load_whiteouts();
    check(m->whiteouts.count("delete.txt") == 1 && m->whiteouts.count("move.txt") == 1 &&
              m->whiteouts.count("block.txt") == 1 && m->wo_count.load() == 3,
          "a restart reads the three persisted whiteouts");

    g_mount.store(nullptr, std::memory_order_release);
    std::printf("whiteout test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
