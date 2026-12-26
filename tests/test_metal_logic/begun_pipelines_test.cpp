// metal_runtime_begun_pipelines.hpp: what a driver did not come back from is left out by the next run, and only that.

#include <cstdio>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "graphics/metal/metal_runtime_begun_pipelines.hpp"

using machlator::gfx::metal::BegunPipelines;

namespace {
int g_failed = 0;
void check(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "ok" : "FAILED", what);
    if (!ok) ++g_failed;
}
bool there(const std::string& path) { return ::access(path.c_str(), F_OK) == 0; }
std::string name(int i) { return "R 00000000000000" + std::to_string(10 + i) + " 0000000000000000 1 126 1 37 0 V2:" + std::to_string(i); }

void test(const std::string& path) {
    ::unlink(path.c_str());
    {
        BegunPipelines b(path);
        check(!b.left_out(name(1)) && !there(path), "a start with nothing to build writes no file");
        for (int i = 0; i < 4; ++i) b.begin(name(i));
        b.end(name(2));
        check(!b.left_out(name(1)), "what this run begins is not left out by it");
    }  // the process ends here with 0, 1 and 3 in the driver's compiler
    {
        BegunPipelines b(path);
        check(b.left_out(name(0)) && b.left_out(name(1)) && !b.left_out(name(2)) && b.left_out(name(3)) && !b.left_out(name(4)),
              "the next run leaves out what was not ended");
        b.begin(name(4));
        b.end(name(4));
        b.begin(name(5));
    }
    {
        BegunPipelines b(path);
        check(b.left_out(name(0)) && b.left_out(name(5)) && !b.left_out(name(4)), "and so does every one after it");
    }
    if (FILE* f = std::fopen(path.c_str(), "a")) {  // killed in the middle of a line
        std::fputs("+R 0000", f);
        std::fclose(f);
    }
    {
        BegunPipelines b(path);
        check(b.left_out(name(0)) && b.left_out(name(5)) && !b.left_out(name(6)), "a line cut off spoils nothing");
        std::vector<std::thread> pool;
        for (int t = 0; t < 4; ++t) {
            pool.emplace_back([&b, t] {
                for (int i = 0; i < 200; ++i) {
                    const std::string n = name(100 + t * 1000 + i);
                    b.begin(n);
                    if (i != 77) b.end(n);
                }
            });
        }
        for (auto& t : pool) t.join();
    }
    {
        BegunPipelines b(path);
        int left = 0;
        for (int t = 0; t < 4; ++t) {
            for (int i = 0; i < 200; ++i) left += b.left_out(name(100 + t * 1000 + i)) ? 1 : 0;
        }
        check(left == 4 && b.left_out(name(100 + 3 * 1000 + 77)) && b.left_out(name(0)), "several threads at once");
        check(!there(path + ".tmp"), "no other file stays");
    }
    ::unlink(path.c_str());
    {
        BegunPipelines b(path);
        check(!b.leave_out_kind(name(1), "shaders A") && !b.leave_out_kind(name(1), ""), "nothing is known of a kind yet");
        b.begin(name(1), "shaders A");
        b.begin(name(2), "shaders B");
        b.end(name(2), "shaders B");
    }  // it ended in 1
    {
        BegunPipelines b(path);
        check(b.left_out(name(1)) && !b.left_out(name(2)) && !b.left_out(name(3)), "its line is left out, no other");
        check(b.leave_out_kind(name(3), "shaders A"), "another line of the same shaders and state is not built");
        check(!b.leave_out_kind(name(4), "shaders B") && !b.leave_out_kind(name(5), ""), "other ones are, and those of no known kind");
        b.begin(name(4), "shaders B");
        b.begin(name(5));
        b.end(name(4), "shaders B");
        b.end(name(5));
    }
    {
        BegunPipelines b(path);
        check(b.left_out(name(3)) && b.left_out(name(1)) && !b.left_out(name(4)) && !b.left_out(name(5)),
              "after that it is left out by its own line");
        check(b.leave_out_kind(name(6), "shaders A"), "and the kind stays known");
    }
    ::unlink(path.c_str());
    {
        BegunPipelines b("");
        b.begin(name(1));
        b.end(name(1));
        check(!b.left_out(name(1)), "without a cache nothing is noted");
        BegunPipelines nowhere("/nonexistent/folder/x.begun.txt");
        nowhere.begin(name(1));
        nowhere.end(name(1));
        check(!nowhere.left_out(name(1)), "nor where no file can be made");
    }
}
}  // namespace

int main() {
    test("/tmp/mlr_begun_pipelines_test_" + std::to_string(static_cast<long>(::getpid())) + ".txt");
    std::printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
