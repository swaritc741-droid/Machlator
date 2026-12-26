// metal_runtime_recent_functions.hpp: which functions the game's last runs made, in memory and in its file.

#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "graphics/metal/metal_runtime_recent_functions.hpp"

using namespace machlator::gfx::metal;

namespace {
int g_failed = 0;
void check(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "ok" : "FAILED", what);
    if (!ok) ++g_failed;
}
off_t size_of(const std::string& path) {
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0 ? st.st_size : -1;
}
std::vector<uint64_t> keys(const RecentFunctions& r) {
    std::vector<uint64_t> out;
    for (const RecentFunction& f : r.earlier()) out.push_back(f.key);
    return out;
}
void run(const std::string& path, const std::vector<uint64_t>& made) {
    RecentFunctions r;
    r.open(path);
    for (const uint64_t k : made) r.made(k, static_cast<uint32_t>(k % 3));
}
using Keys = std::vector<uint64_t>;
}  // namespace

int main() {
    const std::string path = "/tmp/mlr_recent_functions_test_" + std::to_string(::getpid()) + ".idx";
    ::unlink(path.c_str());
    bool fresh = false;
    {
        RecentFunctions r;
        r.made(5, 1);
        check(r.earlier().empty(), "one that is not open knows nothing");
        check(r.open(path, &fresh) && fresh && r.earlier().empty(), "a new file is made");
        r.made(5, 1);
        r.made(4, 0);
        r.made(5, 1);
        r.made(0, 1);
        check(r.earlier().empty() && size_of(path) == 16 + 3 * 16, "each function is written once, and is not one of an earlier run");
    }
    {
        RecentFunctions r;
        check(r.open(path, &fresh) && !fresh && r.earlier() == std::vector<RecentFunction>{{5, 1}, {4, 0}}, "the next run knows them, in order");
    }
    run(path, {7, 4, 8});
    run(path, {});
    {
        RecentFunctions r;
        check(r.open(path) && keys(r) == Keys{7, 4, 8, 5}, "the last run first, no function twice, a run without any is none");
    }
    const off_t whole = size_of(path);
    bool cut_ok = true;
    for (int cut = 1; cut < 32; ++cut) {
        run(path, {99});
        cut_ok = cut_ok && ::truncate(path.c_str(), whole + cut) == 0;
        RecentFunctions r;
        cut_ok = cut_ok && r.open(path) && keys(r) == Keys{7, 4, 8, 5} && ::truncate(path.c_str(), whole) == 0;
    }
    check(cut_ok, "a record that was cut off is dropped");
    {
        FILE* f = std::fopen(path.c_str(), "r+b");
        std::fseek(f, 16 + 4 * 16, SEEK_SET);  // the 7 of the second run
        std::fputc(0x55, f);
        std::fclose(f);
        RecentFunctions r;
        check(r.open(path) && keys(r) == Keys{5, 4} && size_of(path) == 16 + 4 * 16, "nothing is taken from a damaged record on");
    }
    {
        FILE* f = std::fopen(path.c_str(), "r+b");
        std::fseek(f, 8, SEEK_SET);
        std::fputc(0x7f, f);
        std::fclose(f);
        RecentFunctions r;
        check(r.open(path, &fresh) && fresh && r.earlier().empty() && size_of(path) == 16, "a file of another version is started anew");
        r.start_with({{3, 0}, {0, 1}, {2, 1}});
        check(keys(r) == Keys{3, 2}, "with what is known from elsewhere");
        r.made(9, 0);
        r.start_with({{1, 0}});
        check(keys(r) == Keys{3, 2}, "which is asked once");
    }
    {
        RecentFunctions r;
        check(r.open(path, &fresh) && !fresh && keys(r) == Keys{9, 3, 2}, "and kept");
    }
    {
        Keys many;
        for (uint64_t k = 1; k <= 20000; ++k) many.push_back(k);
        run(path, many);
        run(path, many);
        run(path, many);
        RecentFunctions r;
        check(r.open(path) && r.earlier().size() == RecentFunctions::kMost && r.earlier()[0].key == 1 &&
                  size_of(path) == static_cast<off_t>(16 + 16 * RecentFunctions::kMost), "a file that has grown is written anew, no longer than it may be");
        r.made(77777, 2);
    }
    {
        RecentFunctions r;
        check(r.open(path) && r.earlier()[0] == RecentFunction{77777, 2} && r.earlier()[1].key == 1 && size_of(path + ".tmp") == -1,
              "and goes on");
        std::vector<std::thread> t;
        for (uint64_t i = 0; i < 6; ++i) {
            t.emplace_back([&r, i] {
                for (uint64_t k = 0; k < 500; ++k) r.made(100000 + (k * 7 + i * 50) % 900, 1);
            });
        }
        for (auto& th : t) th.join();
        RecentFunctions next;
        bool all = next.open(path);
        size_t of_them = 0;
        for (const uint64_t k : keys(next)) of_them += k >= 100000;
        check(all && of_them > 500 && of_them <= 900, "six threads at once");
    }
    check(!RecentFunctions().open("/nonexistent/dir/x.idx"), "a path that cannot be made");
    ::unlink(path.c_str());
    std::printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
