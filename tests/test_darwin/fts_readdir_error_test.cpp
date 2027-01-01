// fts_read reports FTS_DNR with the readdir error when a folder listing fails in the middle. The real
// runtime/darwin/darwin_fts.cpp is included below; the directory and stat calls after it are this test's fault injector.

#include "../../runtime/darwin/darwin_fts.cpp"

#include <cerrno>
#include <cstdio>
#include <cstring>

namespace machlator::darwin {

int* darwin_errno_ptr() {
    static int value = 0;
    return &value;
}
void sync_darwin_errno_from_host() { *darwin_errno_ptr() = errno; }

extern "C" int darwin_stat(const char* path, DarwinStat* out) {
    std::memset(out, 0, sizeof(*out));
    out->st_mode = path && std::strcmp(path, "/root") == 0 ? 0040000u : 0100000u;
    out->st_ino = 17;
    out->st_dev = 1;
    out->st_nlink = 1;
    return 0;
}
extern "C" int darwin_lstat(const char* path, DarwinStat* out) { return darwin_stat(path, out); }

namespace {
struct FakeDir {
    int reads = 0;
};
DarwinDirent g_entry{};
}

extern "C" void* darwin_opendir(const char*) { return new FakeDir; }

extern "C" DarwinDirent* darwin_readdir(void* raw_dir) {
    auto* dir = static_cast<FakeDir*>(raw_dir);
    if (dir->reads++ == 0) {
        std::memset(&g_entry, 0, sizeof(g_entry));
        std::strcpy(g_entry.d_name, "one");
        g_entry.d_namlen = 3;
        g_entry.d_reclen = sizeof(g_entry);
        g_entry.d_type = 8;  // DT_REG
        return &g_entry;
    }
    errno = EIO;
    *darwin_errno_ptr() = kDarwinEIO;
    return nullptr;
}

extern "C" int darwin_closedir(void* raw_dir) {
    delete static_cast<FakeDir*>(raw_dir);
    errno = EBADF;
    *darwin_errno_ptr() = kDarwinEBADF;  // closedir must not overwrite the read error fts_read reports
    return -1;
}

}  // namespace machlator::darwin

namespace {

int g_failed = 0;
#define CHECK(x) ((x) ? void() : (void)(++g_failed, std::printf("FAILED line %d: %s\n", __LINE__, #x)))

}  // namespace

int main() {
    using namespace machlator::darwin;
    char root[] = "/root";
    char* paths[] = {root, nullptr};
    void* walk = darwin_fts_open(paths, 0x10, nullptr);  // FTS_PHYSICAL
    CHECK(walk != nullptr);

    auto* first = static_cast<Entry*>(darwin_fts_read(walk));
    CHECK(first != nullptr);
    CHECK(first && first->info == 1);  // FTS_D, before the folder is read

    auto* failed = static_cast<Entry*>(darwin_fts_read(walk));
    CHECK(failed == first);
    CHECK(failed && failed->info == 4);  // FTS_DNR
    CHECK(failed && failed->err == kDarwinEIO);
    CHECK(*darwin_errno_ptr() == kDarwinEIO);

    darwin_fts_close(walk);

    void* children_walk = darwin_fts_open(paths, 0x10, nullptr);
    CHECK(children_walk != nullptr);
    auto* parent = static_cast<Entry*>(darwin_fts_read(children_walk));
    CHECK(parent != nullptr);
    CHECK(parent && parent->info == 1);  // FTS_D, before the folder is read
    CHECK(darwin_fts_children(children_walk, 0) == nullptr);

    auto* after_children = static_cast<Entry*>(darwin_fts_read(children_walk));
    CHECK(after_children == parent);
    CHECK(after_children && after_children->info == 4);  // FTS_DNR, not the cut listing fts_children left behind
    CHECK(after_children && after_children->err == kDarwinEIO);
    CHECK(*darwin_errno_ptr() == kDarwinEIO);

    darwin_fts_close(children_walk);
    std::printf(g_failed ? "fts readdir error: FAILED (%d)\n" : "fts readdir error: OK\n", g_failed);
    return g_failed ? 1 : 0;
}
