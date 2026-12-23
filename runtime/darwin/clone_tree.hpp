#pragma once

// clonefile's work: a file, a link or a folder with all it holds, copied so that the copy is whole or not there.
// Host paths and host errno values; tests/test_darwin/clone_tree_test.cpp runs it in WSL.

#include <dirent.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace machlator::darwin {

inline int clone_file_data(const std::string& from, const std::string& to) {
    const int in = ::open(from.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (in < 0) return errno;
    struct stat st {};
    if (::fstat(in, &st) != 0) {
        const int err = errno;
        ::close(in);
        return err;
    }
    const int out = ::open(to.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, st.st_mode & 07777);
    if (out < 0) {
        const int err = errno;
        ::close(in);
        return err;
    }
    int err = 0;
    if (::ioctl(out, FICLONE, in) != 0) {
        std::vector<char> buf(1 << 18);
        for (;;) {
            const ssize_t n = ::read(in, buf.data(), buf.size());
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) err = errno;
            if (n <= 0) break;
            for (ssize_t done = 0; done < n && !err;) {
                const ssize_t w = ::write(out, buf.data() + done, static_cast<size_t>(n - done));
                if (w < 0 && errno != EINTR) err = errno;
                if (w > 0) done += w;
            }
            if (err) break;
        }
    }
    if (!err) {
        ::fchmod(out, st.st_mode & 07777);
        const timespec times[2] = {st.st_atim, st.st_mtim};
        ::futimens(out, times);
    }
    ::close(in);
    if (::close(out) != 0 && !err) err = errno;
    if (err) ::unlink(to.c_str());
    return err;
}

inline void remove_clone(const std::string& path) {
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0) return;
    if (!S_ISDIR(st.st_mode)) {
        ::unlink(path.c_str());
        return;
    }
    if (DIR* d = ::opendir(path.c_str())) {
        while (const dirent* e = ::readdir(d)) {
            const std::string_view name = e->d_name;
            if (name != "." && name != "..") remove_clone(path + "/" + e->d_name);
        }
        ::closedir(d);
    }
    ::rmdir(path.c_str());
}

inline int clone_one(const std::string& from, const std::string& to, int depth) {
    struct stat st {};
    if (::lstat(from.c_str(), &st) != 0) return errno;
    if (S_ISREG(st.st_mode)) return clone_file_data(from, to);
    if (S_ISLNK(st.st_mode)) {
        char target[PATH_MAX];
        const ssize_t n = ::readlink(from.c_str(), target, sizeof(target) - 1);
        if (n < 0) return errno;
        target[n] = 0;
        return ::symlink(target, to.c_str()) == 0 ? 0 : errno;
    }
    if (!S_ISDIR(st.st_mode)) return ENOTSUP;
    if (depth > 64) return ELOOP;
    if (::mkdir(to.c_str(), (st.st_mode & 07777) | 0700) != 0) return errno;
    DIR* d = ::opendir(from.c_str());
    int err = d ? 0 : errno;
    while (d && !err) {
        errno = 0;
        const dirent* e = ::readdir(d);
        if (!e) {
            err = errno;
            break;
        }
        const std::string_view name = e->d_name;
        if (name == "." || name == "..") continue;
        err = clone_one(from + "/" + e->d_name, to + "/" + e->d_name, depth + 1);
    }
    if (d) ::closedir(d);
    if (err) {
        remove_clone(to);
        return err;
    }
    ::chmod(to.c_str(), st.st_mode & 07777);
    const timespec times[2] = {st.st_atim, st.st_mtim};
    ::utimensat(AT_FDCWD, to.c_str(), times, 0);
    return 0;
}

// 0 or an errno. `to` must not exist.
inline int clone_tree(const std::string& from, const std::string& to) { return clone_one(from, to, 0); }

}  // namespace machlator::darwin
