// Lines logged by a static initialiser that runs before logger.cpp's own: this file is linked in front of it (run_early_log_test.py).
// The writer thread starts, falls asleep and is woken again, all before the logger's initialisers had their turn.
// MLR_STATIC_LOG: the log file.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

#include "core/logger.hpp"

using namespace machlator;
static bool g_opened = false;
static const struct First {
    First() {
        g_opened = enable_file_logging(std::getenv("MLR_STATIC_LOG"), false);
        MLR_LOGI("T", "static one");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        MLR_LOGI("T", "static two");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }
} g_first;

static std::string read() {
    std::ifstream in(std::getenv("MLR_STATIC_LOG"));
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

int main() {
    MLR_LOGI("T", "from main");
    std::string text;
    for (int i = 0; i < 100 && text.find("from main") == std::string::npos; ++i) {  // nobody flushes: the writer has to
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        text = read();
    }
    const size_t one = text.find("static one"), two = text.find("static two"), last = text.find("from main");
    const bool ok = g_opened && one != std::string::npos && two != std::string::npos && last != std::string::npos && one < two && two < last;
    std::printf("%s lines of a static initialiser that runs before the logger's are written\n", ok ? "ok  " : "FAIL");
    std::fflush(stdout);
    std::_Exit(ok ? 0 : 1);
}