// clonefile's folder copy (runtime/darwin/clone_tree.hpp) on a Linux file system.
#include "../../runtime/darwin/clone_tree.hpp"

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>

using machlator::darwin::clone_tree;

static int g_checks = 0, g_failed = 0;
#define CHECK(c)                                                    \
    do {                                                            \
        ++g_checks;                                                 \
        if (!(c)) {                                                 \
            ++g_failed;                                             \
            std::printf("FAILED line %d: %s\n", __LINE__, #c);      \
        }                                                           \
    } while (0)

static void put(const std::string& p, const std::string& text) { std::ofstream(p, std::ios::binary) << text; }
static std::string get(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}
static bool there(const std::string& p) {
    struct stat st {};
    return lstat(p.c_str(), &st) == 0;
}

int main() {
    char dir[] = "/tmp/mlr_clone_XXXXXX";
    const std::string d = mkdtemp(dir);
    const std::string big(3'000'000, 'x');
    mkdir((d + "/save").c_str(), 0755);
    mkdir((d + "/save/slot 1").c_str(), 0700);
    mkdir((d + "/save/empty").c_str(), 0755);
    put(d + "/save/userdata.dat", "progress");
    put(d + "/save/slot 1/big.bin", big);
    put(d + "/save/nothing", "");
    chmod((d + "/save/userdata.dat").c_str(), 0640);
    CHECK(symlink("userdata.dat", (d + "/save/link").c_str()) == 0);
    const timespec old[2] = {{1000000000, 0}, {1000000001, 5}};
    utimensat(AT_FDCWD, (d + "/save/userdata.dat").c_str(), old, 0);

    CHECK(clone_tree(d + "/save", d + "/save.work") == 0);
    CHECK(get(d + "/save.work/userdata.dat") == "progress");
    CHECK(get(d + "/save.work/slot 1/big.bin") == big);
    CHECK(there(d + "/save.work/nothing") && get(d + "/save.work/nothing").empty());
    CHECK(there(d + "/save.work/empty"));
    char target[64] = {};
    CHECK(readlink((d + "/save.work/link").c_str(), target, 63) > 0 && !std::strcmp(target, "userdata.dat"));
    struct stat st {};
    CHECK(stat((d + "/save.work/userdata.dat").c_str(), &st) == 0 && (st.st_mode & 0777) == 0640);
    CHECK(st.st_mtim.tv_sec == 1000000001 && st.st_mtim.tv_nsec == 5);
    CHECK(stat((d + "/save.work/slot 1").c_str(), &st) == 0 && (st.st_mode & 0777) == 0700);

    // The copy is its own: a write to it leaves the original as it was.
    put(d + "/save.work/userdata.dat", "changed");
    CHECK(get(d + "/save/userdata.dat") == "progress");

    CHECK(clone_tree(d + "/save", d + "/save.work") == EEXIST);
    CHECK(get(d + "/save.work/userdata.dat") == "changed");  // what was there stays
    CHECK(clone_tree(d + "/none", d + "/x") == ENOENT && !there(d + "/x"));
    CHECK(clone_tree(d + "/save/userdata.dat", d + "/one") == 0 && get(d + "/one") == "progress");
    CHECK(clone_tree(d + "/save/userdata.dat", d + "/one") == EEXIST && get(d + "/one") == "progress");

    // A part that cannot be copied: nothing is left behind.
    CHECK(mkfifo((d + "/save/slot 1/pipe").c_str(), 0600) == 0);
    CHECK(clone_tree(d + "/save", d + "/broken") == ENOTSUP);
    CHECK(!there(d + "/broken"));

    CHECK(std::system(("rm -r '" + d + "'").c_str()) == 0);
    std::printf("clone_tree: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed != 0;
}
