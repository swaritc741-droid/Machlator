// Lines logged before the log file is open (logger.cpp), and where an Unreal game's saved configuration is looked for
// (unreal_config_dirs.hpp). argv[1]: an empty folder.
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "core/logger.hpp"
#include "engines/unreal/unreal_config_dirs.hpp"

using namespace machlator;
static int checks = 0, failed = 0;
static void check(bool ok, const char* what) {
    ++checks;
    if (!ok) ++failed;
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
}
static std::string read(const std::string& p) {
    std::ifstream in(p);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}
static size_t count(const std::string& t, const std::string& w) {
    size_t n = 0;
    for (size_t p = t.find(w); p != std::string::npos; p = t.find(w, p + 1)) ++n;
    return n;
}

// Stands in for the C library's: how often the log was sent to the storage, and what the file held then.
static std::atomic<int> g_syncs{0};
static std::atomic<long long> g_synced_bytes{0};
extern "C" int fdatasync(int fd) {
    struct stat st{};
    if (::fstat(fd, &st) == 0) g_synced_bytes = st.st_size;
    ++g_syncs;
    return 0;
}

// The log goes to the storage about once a second while lines come, and once after the last one.
static void storage_test(const std::string& path) {
    const auto wait = [](int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); };
    check(enable_file_logging(path.c_str(), false), "the storage test's file opens");
    wait(1500);  // what the lines before left to do
    const int before = g_syncs;
    for (int i = 0; i < 25; ++i) {
        MLR_LOGI("T", "steady %d", i);
        wait(100);
    }
    const int steady = g_syncs - before;
    check(steady >= 2 && steady <= 4, "2.5 s of steady lines: two to four times to the storage");
    wait(1600);
    const long long size = static_cast<long long>(read(path).size());
    check(size > 0 && g_synced_bytes == size, "the last line got there as well");
    const int quiet = g_syncs;
    wait(1500);
    check(g_syncs == quiet, "nothing goes there while no line comes");
    MLR_LOGE("T", "an error is written by its own thread");
    wait(1600);
    check(g_syncs > quiet && g_synced_bytes == static_cast<long long>(read(path).size()), "nor is an error line forgotten");
}

// After a phone's restart: no line waits for the second to pass.
static void closely_test(const std::string& path) {
    const auto wait = [](int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); };
    check(enable_file_logging(path.c_str(), false), "the closely kept log's file opens");
    MLR_LOG_STEP("T", "a step");
    flush_log();
    check(!log_kept_closely() && count(read(path), "a step") == 0, "steps are not logged else");
    wait(1500);
    keep_log_closely();
    const auto stored = [&] { return g_synced_bytes == static_cast<long long>(read(path).size()); };
    bool all = true;
    int least = 1 << 30;
    for (int i = 0; i < 20; ++i) {
        const int before = g_syncs;
        MLR_LOGI("T", "kept %d", i);
        int ms = 0;
        while ((count(read(path), "kept " + std::to_string(i) + "\n") == 0 || g_syncs == before) && ms < 500) wait(5), ms += 5;
        all = all && ms < 300 && stored();
        least = std::min(least, ms);
    }
    check(all && least <= 60, "each line is on the storage at once");
    int late = 0;
    const int errors = g_syncs;
    MLR_LOGE("T", "an error in a closely kept log");
    while (g_syncs == errors && late < 1000) wait(5), late += 5;
    check(late < 300 && stored(), "an error line too");
    const int before = g_syncs;
    MLR_LOG_STEP("T", "a step %d", 2);
    check(g_syncs > before && count(read(path), "a step 2\n") == 1 && stored(), "a step's line is there before the thread goes on");
    wait(300);
    const int quiet = g_syncs;
    wait(1500);
    check(g_syncs == quiet, "and nothing goes there while no line comes");
}

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    const std::string dir = argv[1];
    MLR_LOGI("T", "early one");
    MLR_LOGW("T", "early two");
    check(!enable_file_logging((dir + "/no/such/log").c_str(), false), "a file that cannot be opened is refused");
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) threads.emplace_back([t] {
        for (int i = 0; i < 200; ++i) MLR_LOGI("T", "thread %d line %d end", t, i);
    });
    check(enable_file_logging((dir + "/a.log").c_str(), false), "the file opens");
    for (auto& t : threads) t.join();
    MLR_LOGI("T", "late one");
    flush_log();
    std::string a = read(dir + "/a.log");
    check(a.find("early one") < a.find("early two") && a.find("early two") < a.find("late one") &&
          a.find("late one") != std::string::npos, "early lines stand first, in their order");
    check(count(a, "early one") == 1 && count(a, "[I/T] early one\n") == 1, "an early line is whole and there once");
    bool all = true;
    for (int t = 0; t < 4; ++t) for (int i = 0; i < 200; ++i)
        all = all && count(a, "thread " + std::to_string(t) + " line " + std::to_string(i) + " end\n") == 1;
    check(all, "no line of other threads is lost or doubled while the file opens");
    check(enable_file_logging((dir + "/b.log").c_str(), false), "a second file opens");
    MLR_LOGI("T", "second file");
    flush_log();
    const std::string b = read(dir + "/b.log");
    check(count(b, "early") == 0 && count(b, "second file") == 1, "the second file gets no early lines");
    storage_test(dir + "/c.log");
    closely_test(dir + "/d.log");

    namespace fs = std::filesystem;
    const std::string home = dir + "/home";
    check(engines::saved_config_dirs(home).empty(), "no Library folder: nothing found");
    const std::string sup = home + "/Library/Application Support/", prefs = home + "/Library/Preferences/";
    fs::create_directories(sup + "Epic/Pal/Saved/Config/Mac");
    fs::create_directories(sup + "11bitstudios/Frostpunk2/MacSteam/Saved/Config/Mac");
    fs::create_directories(sup + "Unreal Engine/X/Saved/Config/Mac");
    fs::create_directories(prefs + "DeadIsland/MacNoEditor");
    fs::create_directories(prefs + "Unreal Engine");
    std::ofstream(prefs + "com.some.game.plist") << "x";
    auto found = engines::saved_config_dirs(home);
    std::vector<std::string> names;
    for (const auto& d : found) names.push_back(d.name);
    std::sort(names.begin(), names.end());
    check(names == std::vector<std::string>{"11bitstudios/Frostpunk2/MacSteam", "Epic/Pal", "Preferences/DeadIsland"},
          "Unreal 5's, a company's own and Unreal 4's folder are found, nothing else");
    bool paths = true;
    for (const auto& d : found) paths = paths && fs::is_directory(d.path);
    check(paths, "the paths are the folders themselves");
    std::printf("%d checks, %d failed\n", checks, failed);
    std::fflush(stdout);
    std::_Exit(failed ? 1 : 0);  // the log's writer thread never ends: no static destructors under it
}
