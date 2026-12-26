// The file calls that take a folder's descriptor (darwin_errno_fs.cpp), with Darwin's numbers: AT_FDCWD -2, AT_SYMLINK_FOLLOW
// 0x40, AT_SYMLINK_NOFOLLOW 0x20, UTIME_NOW -1, UTIME_OMIT -2. A name that is not there has to be an error: Python's
// Path.touch() asks utimensat first and makes the file only when that fails.
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <ctime>
#include <filesystem>
#include <string>

#include "core/logger.hpp"
#include "darwin/darwin_abi.hpp"

namespace machlator {
void log_msg(LogLevel, const char*, const char*, ...) {}
bool log_first_time(const char*) { return false; }
LogLevel min_log_level() { return LogLevel::Info; }
void flush_log() {}
namespace vfs {  // no network game
bool active() { return false; }
std::string map_path(const std::string& p) { return p; }
void forget_fd(int) {}
}  // namespace vfs
namespace objc {
uintptr_t game_vm_address(const void*) { return 0; }
}  // namespace objc
}  // namespace machlator

using machlator::darwin::DarwinTimespec;
extern "C" {
int* darwin___error();
int darwin_utimensat(int, const char*, const DarwinTimespec*, int);
int darwin_mkdirat(int, const char*, mode_t);
int darwin_renameat(int, const char*, int, const char*);
int darwin_faccessat(int, const char*, int, int);
ssize_t darwin_readlinkat(int, const char*, char*, size_t);
int darwin_symlinkat(const char*, int, const char*);
int darwin_linkat(int, const char*, int, const char*, int);
int darwin_fchownat(int, const char*, uid_t, gid_t, int);
}

namespace {
constexpr int kCwd = -2, kNoFollow = 0x20, kFollow = 0x40;
int g_failed = 0, g_checks = 0;
void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) ++g_failed;
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    std::fflush(stdout);
}
bool fails(long r, int err) { return r == -1 && *darwin___error() == err; }
bool there(const std::string& p) {
    struct stat st{};
    return ::lstat(p.c_str(), &st) == 0;
}
void put(const std::string& p) {
    const int fd = ::open(p.c_str(), O_CREAT | O_WRONLY, 0600);
    if (fd >= 0) ::close(fd);
}
time_t mtime(const std::string& p) {
    struct stat st{};
    return ::lstat(p.c_str(), &st) == 0 ? st.st_mtim.tv_sec : -1;
}
time_t atime(const std::string& p) {
    struct stat st{};
    return ::lstat(p.c_str(), &st) == 0 ? st.st_atim.tv_sec : -1;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    const std::string dir = argv[1], file = dir + "/file", link = dir + "/link";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir + "/sub");
    const int d = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY), sub = ::open((dir + "/sub").c_str(), O_RDONLY | O_DIRECTORY);
    if (d < 0 || sub < 0) return 2;

    check(fails(darwin_utimensat(kCwd, file.c_str(), nullptr, 0), 2), "utimensat: a file that is not there is ENOENT");
    check(!there(file), "... and is not made");
    check(fails(darwin_utimensat(d, "file", nullptr, 0), 2), "... below an open folder too");
    put(file);
    const DarwinTimespec old[2] = {{1000, 0}, {2000, 0}};
    check(darwin_utimensat(kCwd, file.c_str(), old, 0) == 0 && atime(file) == 1000 && mtime(file) == 2000,
          "utimensat sets both times");
    const DarwinTimespec keep[2] = {{5, -2}, {3000, 0}};
    check(darwin_utimensat(d, "file", keep, 0) == 0 && atime(file) == 1000 && mtime(file) == 3000,
          "UTIME_OMIT leaves one as it is");
    const DarwinTimespec now[2] = {{5, -2}, {5, -1}};
    check(darwin_utimensat(d, "file", now, 0) == 0 && atime(file) == 1000 && std::time(nullptr) - mtime(file) < 60,
          "UTIME_NOW is the time now");
    check(darwin_utimensat(d, "file", nullptr, 0) == 0 && std::time(nullptr) - atime(file) < 60, "no times: both are now");

    check(darwin_symlinkat("file", d, "link") == 0 && std::filesystem::read_symlink(link) == "file",
          "symlinkat keeps what the link says");
    char b[64] = {};
    check(darwin_readlinkat(d, "link", b, sizeof(b)) == 4 && std::string(b, 4) == "file", "readlinkat reads it");
    check(fails(darwin_readlinkat(d, "file", b, sizeof(b)), 22), "... and refuses a plain file");
    check(darwin_utimensat(d, "link", old, kNoFollow) == 0 && mtime(link) == 2000 && mtime(file) != 2000,
          "AT_SYMLINK_NOFOLLOW: the link's own times");

    check(darwin_mkdirat(d, "made", 0755) == 0 && std::filesystem::is_directory(dir + "/made"), "mkdirat makes a folder");
    check(fails(darwin_mkdirat(d, "made", 0755), 17), "... once");
    check(fails(darwin_mkdirat(d, "no/made", 0755), 2), "... and not below one that is not there");
    check(darwin_faccessat(d, "file", R_OK, 0) == 0, "faccessat finds a file");
    check(fails(darwin_faccessat(d, "nothing", F_OK, 0), 2), "... and not one that is not there");
    check(fails(darwin_faccessat(d, "", F_OK, 0), 2), "an empty name is not the folder itself");
    check(fails(darwin_faccessat(77, "file", F_OK, 0), 9), "a closed descriptor is EBADF");
    check(fails(darwin_faccessat(d, nullptr, F_OK, 0), 14), "no name is EFAULT");

    check(darwin_linkat(d, "file", sub, "hard", 0) == 0 && std::filesystem::hard_link_count(file) == 2, "linkat between folders");
    check(darwin_linkat(d, "link", d, "hard2", kFollow) == 0 && std::filesystem::hard_link_count(file) == 3,
          "AT_SYMLINK_FOLLOW: the file the link names");
    check(darwin_renameat(d, "file", sub, "moved") == 0 && !there(file) && there(dir + "/sub/moved"), "renameat between folders");
    check(fails(darwin_renameat(d, "file", sub, "moved"), 2), "... and not a file that is gone");
    check(darwin_fchownat(sub, "moved", ::getuid(), ::getgid(), 0) == 0, "fchownat to the same owner");
    check(fails(darwin_fchownat(sub, "nothing", ::getuid(), ::getgid(), kNoFollow), 2), "... and not of a file that is not there");
    std::filesystem::remove_all(dir);
    std::printf("calls with a folder's descriptor: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
