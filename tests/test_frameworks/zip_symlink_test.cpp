// zip::extract never writes through a symbolic link below the destination folder. The destination itself may be
// one, as before, but a pre-existing linked folder inside it is what ditto answers with "Not a directory" -- the files
// already written stay, nothing outside is touched, and nothing after the bad entry is written.

#include "../../runtime/frameworks/zip_extract.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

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

bool path_exists(const std::string& path) {
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0;
}

bool is_link(const std::string& path) {
    struct stat st {};
    return ::lstat(path.c_str(), &st) == 0 && S_ISLNK(st.st_mode);
}

std::string text_of(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3 || (std::string(argv[2]) != "error" && std::string(argv[2]) != "link-error" && std::string(argv[2]) != "ok")) {
        std::fprintf(stderr, "usage: %s <prepared folder> error|link-error|ok\n", argv[0]);
        return 2;
    }
    const std::string root = argv[1];
    const std::string mode = argv[2];
    const bool want_error = mode != "ok";
    const std::string dst = root + "/dst";
    const std::string outside = root + "/outside";

    const auto r = machlator::frameworks::zip::extract(root + "/archive.zip", dst, nullptr, nullptr);
    std::printf("extract: ok=%d files=%llu error=%s\n", r.ok ? 1 : 0, static_cast<unsigned long long>(r.files),
                r.error.c_str());

    if (want_error) {
        check(!r.ok, "an entry below a linked folder is refused");
        check(r.error.find("Not a directory") != std::string::npos, "the error is ditto's: Not a directory");
        check(text_of(dst + "/before.txt") == "before", "the file before the bad one is extracted as before");
        check(r.files == 1, "the result counts exactly that file");
        if (mode == "error") {
            check(!path_exists(outside + "/bad.txt"), "nothing is written outside the destination");
            check(!path_exists(dst + "/after.txt"), "nothing after the bad entry is written");
        } else {
            check(!path_exists(outside + "/link"), "no archive link is made outside the destination");
        }
        check(is_link(dst + "/sub"), "the linked folder itself is left alone");
    } else {
        check(r.ok, "a destination root that is itself a link stays allowed");
        check(text_of(dst + "/before.txt") == "before", "the first file is extracted through the root link");
        check(text_of(dst + "/sub/bad.txt") == "bad", "a file in a real folder below it is extracted");
        check(text_of(dst + "/after.txt") == "after", "the last file is extracted");
        check(is_link(dst + "/sub/point") && text_of(dst + "/sub/point") == "before", "an archive link in a real folder is still made");
    }

    std::printf("zip symlink test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
