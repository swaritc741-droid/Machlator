// One session of a game on the phone, for run_steam_cloud_test.py: steam_cloud.cpp (built with MLR_STEAM_CLOUD_TEST)
// against linux/tests/fake_steamclient.cpp.
//   driver <data dir> <home> <Steam's mode before> <Steam's mode after> <what the game does> [the player's choice]
// The choice: 0 the cloud's copies, 1 the phone's, -1 none (as without a screen to ask on).
// Environment of its own: STOP_AT=<n>: the player does not wait once file n of the upload after the game begins;
// SECOND_CALLER=1: the upload after the game is asked for by two threads at once; HOST_LOST=1: the Steam host does not
// come back when it is started anew; PHONE_HTTP: the phone has an HTTP stack of its own, which answers ("ok", after
// PHONE_SLOW milliseconds), fails ("fail") or never answers, and the player stops waiting for it ("hang").
#include <dlfcn.h>
#include <signal.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include "core/logger.hpp"
#include "frameworks/host_net.hpp"
#include "frameworks/steam_bridge.hpp"
#include "frameworks/steam_cloud.hpp"

namespace machlator {
void log_msg(LogLevel, const char*, const char* fmt, ...) {
    va_list a;
    va_start(a, fmt);
    std::vfprintf(stdout, fmt, a);
    va_end(a);
    std::fputc('\n', stdout);
}
}  // namespace machlator

namespace machlator::frameworks {
const std::string& app_bundle_id() {
    static const std::string id = "com.example.game";
    return id;
}
bool steam_bridge_enabled() { return true; }
void steam_bridge_restore_signals(const char*) {}
bool steam_bridge_client(SteamClientCalls& c) {
    static void* lib = dlopen(std::getenv("FAKE_STEAMCLIENT"), RTLD_NOW);
    if (!lib) {
        std::printf("dlopen: %s\n", dlerror());
        return false;
    }
    c.create_interface = reinterpret_cast<decltype(c.create_interface)>(dlsym(lib, "CreateInterface"));
    c.get_callback = reinterpret_cast<decltype(c.get_callback)>(dlsym(lib, "Steam_BGetCallback"));
    c.free_last_callback = reinterpret_cast<decltype(c.free_last_callback)>(dlsym(lib, "Steam_FreeLastCallback"));
    c.get_call_result = reinterpret_cast<decltype(c.get_call_result)>(dlsym(lib, "Steam_GetAPICallResult"));
    return true;
}
}  // namespace machlator::frameworks

namespace {
int g_choice = -1;
int g_stop_at = 0;
std::atomic<int> g_requests{0}, g_most{0};  // the phone's own requests under way, and the most there were
}  // namespace

namespace machlator::frameworks {
bool host_http_available() { return std::getenv("PHONE_HTTP") != nullptr; }
void host_http_request(const HostHttpRequest& req, HostHttpResponse& resp) {
    const std::string how = std::getenv("PHONE_HTTP");
    const int now = ++g_requests;
    for (int most = g_most; now > most && !g_most.compare_exchange_weak(most, now);) {}
    const char* slow = std::getenv("PHONE_SLOW");
    std::this_thread::sleep_for(std::chrono::milliseconds(slow ? std::atoi(slow) : 0));
    if (how == "hang") {
        steam_cloud_stop_upload();
        std::this_thread::sleep_for(std::chrono::seconds(60));
    }
    using Request = bool (*)(int, const char*, const char*, size_t, int*, std::string*);
    static const auto request = reinterpret_cast<Request>(dlsym(dlopen(std::getenv("FAKE_STEAMCLIENT"), RTLD_NOW), "FakeRequest"));
    std::string answer;
    if (how == "fail") {
        resp.error = -1001;
        resp.message = "timed out";
    } else if (request(req.method == "PUT" ? 4 : req.method == "GET" ? 1 : 3, req.url.c_str(),
                       reinterpret_cast<const char*>(req.body.data()), req.body.size(), &resp.status, &answer)) {
        resp.body.assign(answer.begin(), answer.end());
    } else {
        resp.error = -1005;
        resp.message = "connection lost";
    }
    --g_requests;
}
}  // namespace machlator::frameworks

int main(int argc, char** argv) {
    using namespace machlator::frameworks;
    if (argc < 6) return 2;
    if (argc > 6) g_choice = std::atoi(argv[6]);
    if (const char* s = std::getenv("STOP_AT")) g_stop_at = std::atoi(s);
    setenv("HOME", argv[2], 1);
    signal(SIGUSR1, [](int) { steam_cloud_stop_upload(); });  // the stand-in's stop_in_put, stop_in_wait
    set_cloud_choice_sink([](const char* line) {
        std::printf("ASKED %s -> %d\n", line, g_choice);
        return g_choice;
    });
    set_cloud_upload_sink([](const char* line) {
        std::printf("UPLOAD %s\n", line);
        int at_end = 0, file = 0;
        if (std::sscanf(line, "%d\t%d", &at_end, &file) == 2 && at_end == 1 && g_stop_at && file == g_stop_at) {
            steam_cloud_stop_upload();
        }
    });
    set_cloud_host_refresh_sink([] {
        std::printf("HOST ANEW\n");
        return std::getenv("HOST_LOST") == nullptr;
    });
    setenv("FAKE_MODE", argv[3], 1);
    steam_cloud_before_start(argv[1]);
    std::printf("GAME\n");
    std::fflush(stdout);
    if (std::system(argv[5]) != 0) return 3;
    setenv("FAKE_MODE", argv[4], 1);
    if (std::getenv("SECOND_CALLER")) {
        std::thread other([] { steam_cloud_after_game(); });
        steam_cloud_after_game();
        other.join();
    } else {
        steam_cloud_after_game();
    }
    std::printf("END %d\n", steam_cloud_uploading_after_game() ? 1 : 0);
    std::printf("PHONE'S REQUESTS AT ONCE %d\n", g_most.load());
    return 0;
}
